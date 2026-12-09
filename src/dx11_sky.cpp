// ============================================================================
// dx11_sky.cpp — 动态天空/体积云 DX11 后处理 pass 实现
//
// 帧结构 (与 ripples 同族的后处理管线):
//   1. scenesnap::srv(): 帧首共享场景快照 (合成 pass 保留非天空像素 + 边缘融合)
//   2. cloud pass (节流 maxHz): 低分辨率 raymarch → cloudRT
//   3. sky pass (每帧): 解析大气+日月+星空+云合成 → mask 内替换写回 RT
// 合成 pass 每帧执行 (廉价), 仅重的云 raymarch 节流 — 无跳帧闪烁问题。
// ============================================================================

#include "crt_safe.h"
#include "dx11_sky.h"
#include "input_core.h"  // (#3049) 统一事件系统: Shift电平单一真值
#include "dx11_context.h"
#include "dx11_ocean.h"     // radLutSrv (#2795 ps_sky 天空辐射LUT查表)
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
#include "i18n.h"            // #2762 天体名 toast (i18n 标准接口)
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

// #13708-1 后台防误画云: 键盘焦点丢失标记 (input_handler WM_KILLFOCUS 追踪,
// 全局作用域外部链接 — 匿名 ns 内 extern 会解析为内部链接 C7631)
extern bool g_fccKeyboardFocusLost;
// (#3088) 启动打点基准 (main_dx11.cpp main 入口置位) — 同上传入全局作用域声明,
// bake/srv/domeReady 日志用它做天空就绪时序归因
extern double g_fccBootT0;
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
    float blockX, blockY, domeSize, trailOffX;  // r11 (#2100 dome: 块偏移/尺寸;
                                                 // w=#2804 trail活场采样风补偿偏移X —
                                                 // 脏块live直写专用, 冻结快照=0)
    float morphLive, brushOn, brushK, trailOffY;  // r12 (#2908 x=morph演化 z 轴坐标:
                                        // 快照冻结·CPU逐帧积分, 见 ps_clouds kMorphZ;
                                        // #2663 y=云层轨迹交互开关: |滑条|>0或排空窗;
                                        // #2851 z=族别竖向发育量 rodDev — 仅诊断回读,
                                        // march 自行按 skTrailDev 同式算;
                                        // w=#2804 trail活场采样风补偿偏移Y —
                                        // 脏块live直写专用, 冻结快照=0)
    float trailAabb[4];                          // r13 (#13762) trail场世界xz AABB
    float trailGenOff[4];                        // r14 (#2870) 生成场世界域风补偿
                                                 //     xy=off (驱散场 r11.w/r12.w
                                                 //     为方向域; 生成场平面世界XZ域)
    float trailGenAabb[4];                       // r15 (#2870) 生成场世界xz AABB
                                                   // (xmin,xmax,zmin,zmax) — march brush
                                                   // 分支域剔除: 域外场恒0, 跳过2×采样
                                                   // 与管几何ALU (数学等价)
    float lightPack, weatherPack, weatherQ, lpPad2;  // r16 (#2873) x=1: 本 pass 只把云
                                                    // 重光照常量(atmoSun/ambS/atmoGnd/haze)
                                                    // 打包写入 2×2 RT (march 整段跳过);
                                                    // 合成端 ps_sky t19 逐像素实时重光照
                                                    // — 与 ps_clouds.hlsl r16 严格一致
                                                    // (#3082 W) y=1: 天气场烘焙 pass;
                                                    // z=天气场半幅 (wq 单位, =farM/6000;
                                                    // 0=未烘焙→消费端逐位回退解析式)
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
    float cloudWind2[2], cloudAltM, cloudGateY;   // r17 (#2100 advection; w=云合成仰角门限)
    float ageShow, agePrev, hoverCon, lineCon;  // r18 (#2100 快照年龄;
                                               // z=#2793 hover星座idx+1 星点加亮门控;
                                               // w=#13708 连线绘制域: 0=无/1..88单星座/999全显
                                               // — 全显时hover不清连线, 与z独立)
    float deformOn, deformDiv, moonDiskSz, aqMode;  // r19 (#2191 布料变形场跟随;
                                                   // z=#2762 月亮盘直径(度, 滚轮缩放);
                                                   // w=#2281 I5 aq档位 0无/1低/2中/3高/4auto)
    float flashCore, flashImgX, flashImgY, hdrOut; // r20 (#10323 live闪核/闪点图片UV;
                                                   // w=#2564 HDR: 1=主RT线性光, ps_sky
                                                   // 跳过tonemap写线性·exposure)
    float trailBox[4];   // r21 (#2804) 纯trail合成裁剪盒: xy=min图片UV zw=max;
                         // x>z=禁用。coverage≈0 时 dome 非零域=trail AABB 屏幕投影,
                         // 盒外合成端跳过 dome 双快照 B-spline 采样 (数学等价)
    float trailLive[4];  // r22 (#2804/#13987) x=脏块live直写激活(合成端 blend
                         // override 门控) y=live窗(s, 场年龄超过此值=已烘焙, 交还
                         // crossfade) z=#2851 云底基准高度(地板后) w=#2851 柱高
                         // (合成端 mask 按立柱跨度双点采样)
    float cloudClip, cloudBaseF, cloudWindPrev2[2];   // r23 (#2865) x=合成裁剪开关:
                           // 由 dome **baked 内容镜像**决定 (旧 shader 端 cov<=0.003 实时判定
                           // 会把仍含云的 show 整段跳过 = 云层整体/部分消失)。
                           // y=#2873 show 冻结云底高度 m (s_showSnap.altitude) —
                           // 合成端远距雾化 distKm 与 march t0 同源;
                           // zw=#3139 prev 自己的冻结风·kAdvectK (prev 采样 advection
                           // 回查用 — 与 prev 烘焙域精确同源, 风滑条变化期不再错位)
    float ringJ[4];        // r24 (#2887) 木星环: xyz=环平面法向wd(与行星同链) w=启用
    float ringS[4];        // r25 (#2887) 土星环: xyz=法向wd(同链) w=启用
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
        FILE* f = fcc::fileOpen(logPath, "a");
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
    // (#3088) 提前至启动窗口段(与WARP先行图/解码并行)烘焙 → 让位给出图关键链,
    // 空闲CPU照跑, 竞争时被抢占; 天空渐现语义本就容忍烘焙晚到
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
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
                // (#3088) worley 复用: px[1..3] 与 wv 三项同源, 旧对同参数重复
                // 求值(6次→3次, 省约44%算力; FP逐位一致, 零画质变化)
                float w12 = bakeWorley(u, v, w, 12.0f);
                float w17 = bakeWorley(u, v, w, 17.0f);
                float w24 = bakeWorley(u, v, w, 24.0f);
                float wv = w12 * 0.625f + w17 * 0.25f + w24 * 0.125f;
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
                px[1] = bakeFToH(w12);
                px[2] = bakeFToH(w17);
                px[3] = bakeFToH(w24);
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
    // (#3088) CPU 段与设备无关(旧 !g_dx11.device 早退使烘焙只能在设备就绪后
    // 开跑)→ 提前至启动窗口段/WARP 先行图期间; 上传经 mainThreadPost 投递,
    // 设备未就绪时重试投递等待泵送, 语义不变。
    if (s_bakeDone || s_noise3DSrv) return;
    s_bakeDone = true;
    const double t0 = platformGetTime();
    bakeLog("[sky] bake 开始 (+%.0fms)", (t0 - g_fccBootT0) * 1000.0);
    const UINT N = 128;
    int nth = (int)std::thread::hardware_concurrency();
    if (nth < 1) nth = 1;
    if (nth > 32) nth = 32;   // (#3088) 高核数机器提高并行度(旧 cap 16); 结果与线程数无关
    // ── CPU 生成噪声 (多线程, 与 cs_bake 同源数学) ──
    std::vector<unsigned short> vox((size_t)N * N * N * 4);
    {
        BakeStats st;
        st.data = vox.data();
        std::vector<std::thread> ths;
        for (int i = 0; i < nth; i++) ths.emplace_back(bakeWorker, &st, (int)N);
        for (auto& t : ths) t.join();
    }
    bakeLog("[sky] bake vox 完成 %.0fms", (platformGetTime() - t0) * 1000.0);
    // ── mip 链 (层纹根修): march 步距 44~264m(dtCap=0.12·thick) vs 纹理
    // texel 97.7m(基础)/26m(detail) 欠采样 → 步进×纹理周期结构(worley 格线
    // 1042m + detail 高频)拍频 = 层纹 (#风主 S4 对照实验实锤: dtCap 固定
    // 88m 有改善)。预滤波 mip 链 + 按步距 LOD 采样 = 任意步距等效过采样
    // (覆盖/步距不变→云厚度感不变, 性能零变化)。CPU box 2×2×2 下采样。
    static const int kMips = 8;   // 128,64,32,16,8,4,2,1
    std::vector<std::vector<unsigned short>> mips(kMips);
    mips[0] = std::move(vox);
    // (#3088) 各级按 z 切片并行下采样 (切片互相独立 → 结果与线程数无关, 逐位一致)
    for (int m = 1; m < kMips; m++) {
        const int ns = N >> m, nb = N >> (m - 1);
        mips[m].resize((size_t)ns * ns * ns * 4);
        const unsigned short* src = mips[m - 1].data();
        unsigned short* dst = mips[m].data();
        const size_t xy = (size_t)nb * 4;        // y+1 行
        const size_t zp = (size_t)nb * nb * 4;   // z+1 切片
        std::atomic<int> nextZ{ 0 };
        auto mipWorker = [&] {
            for (;;) {
                const int z = nextZ.fetch_add(1);
                if (z >= ns) return;
                unsigned short* d = dst + (size_t)z * ns * ns * 4;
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
                            *d++ = bakeFToH(v * 0.125f);
                        }
                    }
            }
        };
        int nm = (std::min)(nth, (std::max)(ns, 1));   // 小级片数不足时自动降并行
        std::vector<std::thread> mths;
        for (int i = 0; i < nm; i++) mths.emplace_back(mipWorker);
        for (auto& t : mths) t.join();
    }
    bakeLog("[sky] bake mip链完成 累计%.0fms", (platformGetTime() - t0) * 1000.0);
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
    // (#3088) 烘焙可早于 DX11 初始化开跑 → 设备未就绪时重试投递等待泵送
    // (主线程泵到设备已建才上传; shared_ptr<function> 自持有重投闭包)。
    auto up = std::make_shared<std::function<void()>>();
    *up = [mipsPtr, up] {
        if (!g_dx11.device || !g_dx11.context) { fcc::mainThreadPost(*up); return; }
        bakeCloudNoiseUpload(std::move(*mipsPtr));
    };
    fcc::mainThreadPost(*up);
    bakeLog("[sky] bake CPU段完成 %.0fms (上传已投递)",
            (platformGetTime() - t0) * 1000.0);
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
    bakeLog("[sky] 云噪声 3D 纹理烘焙完成 srv=%d (+%.0fms)", s_noise3DSrv ? 1 : 0,
            (platformGetTime() - g_fccBootT0) * 1000.0);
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
    // (#3139十轮) 全 mip 链视图: 仅 GenerateMips 用。合成端 .srv 限 mip0 —
    // 8 mip 后 MIN_MAG_MIP_LINEAR 在 LOD>0 处会采到轮换间 stale 的 mip1+
    // 且 GenerateMips 时刻内容阶跃 = 新引入 4Hz 跳变源 (本 bug 同族)。
    ID3D11ShaderResourceView* srvMip;
};
static DomeRT s_dome[3] = {{nullptr, nullptr, nullptr, nullptr}};
// (#3139十轮) 低频 hEff 场: dome show 的 mip 降采样 (96×96) hf=b/(g+b)
// → hEff 下传 t20。跨域稳定 (域平移 43m ≪ texel 360m) = 轮换跳变 <10m,
// 修正体积误差云团级主成分 (per-pixel c0 跳 400m = 光影层抖动根因)。
static constexpr int kHEffN = 96;
static ID3D11Texture2D* s_hEffTex = nullptr;
static ID3D11ShaderResourceView* s_hEffSrv = nullptr;
static ID3D11Texture2D* s_hStage = nullptr;     // mip 读回 staging (RGBA16F)
static float s_hEffData[kHEffN * kHEffN] = { 0.0f };      // t20 下传内容(prev→show ramp)
static float s_hEffPrevF[kHEffN * kHEffN] = { 0.0f };    // 上周期场 (ramp 起点)
static float s_hEffShowF[kHEffN * kHEffN] = { 0.0f };    // 本周期场 (ramp 终点)
static double s_hEffBlendT0 = 0.0;                       // ramp 起点 (pump 时刻)
static float s_hEffBlendDur = 0.25f;                     // ramp 分母 = 本周期 crossfade
static float s_hEffLastA = -1.0f;                        // 上帧 ramp α (饱和后免重传)
static bool s_hEffValid = false;
static int s_hEffPend = 0;       // (#3139十轮) 轮换入队的 mip 读回剩余帧数
static int s_domeWrite = 0, s_domeShow = -1, s_domePrev = -1;
static bool s_domeReady = false;      // 首个完整快照完成前不合成
static int s_cloudW = 0, s_cloudH = 0;

// 周期冻结快照状态 (march CB 的全部时变量)
struct DomeSnap {
    double t;                              // st.timeSec
    double morph;                          // #2100 演化相位 (#2908: 3D噪声 z 轴时间坐标, 快照冻结)
    float sunDir[3], moonDir[3], dayF, moonI;
    float sunColor[3], moonColor[3], flash, flashX, flashY;
    float turbidity, horizonV;
    // (#2865) 云形参数入快照 — 同一 dome 纹理内 64 块与 show 上的即时重 march
    // 共用同一套参数 (旧: march 直读实时滑条 → 块间混装新旧参数 = 拖覆盖率
    // 时块状递次硬边界 + 直写区与周围台阶)。detailAmp 冻结时按当帧画质档折算。
    float coverage, density, detailAmp, altitude, thickness, evolve;
    // (#2872) 云风同样必须冻结: march 形态域 q = p − windVec·time (time=快照
    // 冻结时刻), 周期内实时风变动会让先后烘焙的块云形错位 = 8×8 块硬边界。
    float windX, windZ;
    // (#3139) 平流有效系数冻结 (天顶角速帽, 见 s_advectK): 快照纹理按冻结 k
    // 烘焙 → 合成回查用同一 k = 轮换代数相消不被帽的逐帧变化破坏
    float advectK;
    // (#2872) march 步进数也冻结 (画质档变化必重建 dome → 整周期复位, 但同纹理
    // 内混用新旧步进数仍会块间错位; 单一来源=快照)
    float steps, lightSteps;
};
static DomeSnap s_snap = {};

// #2100 演化相位 CPU 积分: 滑条变更只改速率不改相位 (旧 time·0.05·evolve
// 直接乘 = uptime 小时级相位×Δevolve 瞬移 = 演化跳变根因; 参考 cloud_sky.gd
// 位置积分同构)。#2908 方案A: 语义=3D噪声 z 轴时间坐标 (非 cos 相位),
// wrap 4096 大周期 — 详见 frame() 内推进处注释
static double s_morphPhase = 0.0;
static double s_morphLastT = -1.0;
static double s_swapT = -1.0, s_cycleDur = 0.53;
static double s_showT = -1.0, s_prevT = -1.0;   // 快照capture时刻 (#2100 advection)
static double s_cycleStartT = -1.0;   // #2589 稳态周期开始时刻 (时间驱动块进度)
// (#2865) 云形参数冻结: 周期起始 (轮换) 与重建上升沿各一次; 重建期间不再变更
// → 一套参数一次成图, 变更经 crossfade 整体揭示 (旧 march 直读实时滑条 = 块间
// 混装新旧参数 = 拖覆盖率块状递次硬边界)。detailAmp 冻结时按当帧画质档折算。
// (#2872) march 步进数镜像 (dome 段每帧按画质档更新, snapFreezeAll 入快照) —
// 同一纹理内所有块与 show 即时重 march 共用同一步进数。
static float s_marchSteps = 64.0f, s_marchLightSteps = 3.0f;
static double s_blkCalMs = -1.0;   // (#3082 W+T) march 单块真实 GPU 价自标定 (ms, -1=未标定)
// (#2865) 云介质平流标度单一常量 (风主#14335②④根修): 场风平流
// (ps_cloud_trail r2)/march 内部漂移 (cb.windX/Z)/dome 显示 advection
// (cb.cloudWind2)/trail 采样风补偿偏移/场 AABB 平移 五处共用同一值。
// 双端各自硬编码曾致 live 直写与周期块材质错位 = 逆风划云轨迹头部硬边界。
static constexpr float kCloudAdvectK = 0.6f;
// (#3139) 平流有效风帽 (天顶视在角速度上限): |W_eff| = |raw|·k ≤ kAdvectOmegaCap·
// cloudAltitude。动因: dome 方向图+快照重投影的几何近似只在 W_eff·周期 ≪ 视距内
// 成立 — 极端风速 (实测 alt600m·W_eff600m/s → 天顶 57°/s, 地平 0.4°/s, 差动130×)
// 下跨仰角差动剪切把云团拉斜变长且 slab 高度差重投影误差放大; 帽=7°/s 天顶角速
// 使剪切/重投影残差回到不可辨量级。快照经 advectK 冻结帽值 → 轮换代数相消不变。
static constexpr float kAdvectOmegaCap = 0.30f;   // rad/s (≈17°/s; 拉伸消失验收
                                                  // 0.12 基础上提速 2.5×, 周期自
                                                  // 适应收紧已把快照残差压回 15m)
static float s_advectK = kCloudAdvectK;
static void snapFreezeCloud(DomeSnap& s, const weather::Params& p) {
    const int em = (int)aq::effectiveMode();
    s.coverage = p.cloudCoverage;
    s.density = p.cloudDensity;
    s.detailAmp = p.cloudDetail *
        ((em == (int)aq::Mode::Low) ? 0.5f : (em == (int)aq::Mode::Mid) ? 0.75f : 1.0f);
    s.altitude = p.cloudAltitude;
    s.thickness = p.cloudThickness;
    s.evolve = p.cloudEvolve;
}
// (#2865) 光照类字段冻结 (可逐帧更新 — 不参与 advection 时基)
static void snapFreezeLight(DomeSnap& s, const weather::Params& p,
                            const weather::State& st) {
    memcpy(s.sunDir, st.sunDir, sizeof(s.sunDir));
    memcpy(s.moonDir, st.moonDir, sizeof(s.moonDir));
    s.dayF = st.dayF; s.moonI = st.moonI;
    memcpy(s.sunColor, st.sunColor, sizeof(s.sunColor));
    memcpy(s.moonColor, st.moonColor, sizeof(s.moonColor));
    s.flash = st.flash; s.flashX = st.flashX; s.flashY = st.flashY;
    s.turbidity = p.turbidity; s.horizonV = st.horizonV;
}
// (#2865) 全量冻结 (时基+演化相位+光照+云形) — 单一实现, 站点 (首周期初始化 /
// 重建上升沿 / 周期轮换) 禁止各自手写子集 (旧各站点字段集合不一致: flashX/Y
// 缺失、云形参数根本没进快照)
static void snapFreezeAll(DomeSnap& s, const weather::Params& p,
                          const weather::State& st) {
    s.t = st.timeSec; s.morph = s_morphPhase;
    snapFreezeLight(s, p, st);
    snapFreezeCloud(s, p);
    s.windX = st.cloudWindX;   // (#2872) 形态域风基准 (march 端与 time 同源)
    s.windZ = st.cloudWindZ;
    s.advectK = s_advectK;     // (#3139) 平流有效系数随快照冻结 (帽逐帧变化
                                // 不进冻结域 → 轮换代数相消不被破坏)
    s.steps = s_marchSteps;    // (#2872) 步进数同源
    s.lightSteps = s_marchLightSteps;
}
// (#2873) 纹理已烘焙光照与 live 光照差是否超阈 (方向 dot<0.99452≈6°)。
// 只用于判定 show 是否需要整幅 live 重 march — 色/相位/强度/银边由合成端逐像素
// 实时施加 (零滞后), 此处只管向光 od **自阴影分布** (柔和低频项), 故阈值取粗:
// autoCycle 连续漂移下取细阈值 = 整幅重烘高频触发, 实测单块 High≈1.8ms GPU →
// 200fps→35fps (风主#14450)。
static bool lightDiffers(const DomeSnap& s, const weather::Params& p,
                         const weather::State& st) {
    auto dot3 = [](const float* a, const float* b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    auto cmax = [](const float* a, const float* b) {
        return (std::max)(std::fabs(a[0] - b[0]),
                          (std::max)(std::fabs(a[1] - b[1]), std::fabs(a[2] - b[2])));
    };
    return dot3(s.sunDir, st.sunDir) < 0.99452f ||
           dot3(s.moonDir, st.moonDir) < 0.99452f ||
           cmax(s.sunColor, st.sunColor) > 0.15f ||
           cmax(s.moonColor, st.moonColor) > 0.15f ||
           std::fabs(s.dayF - st.dayF) > 0.15f ||
           std::fabs(s.moonI - st.moonI) > 0.12f ||
           std::fabs(s.turbidity - p.turbidity) > 0.2f;
}
// ── (#2804/#13987) 脏块 live 直写: 笔迹即时可见 + 周期率恒定 ──
static DomeSnap s_showSnap = {};      // show 纹理生成参数 (轮换时=刚完成 write 所用快照)
static DomeSnap s_prevSnap = {};      // (#2908) prev 纹理参数快照 (轮换时随 show
                                       // 滚动; 云影 morphEff 插值起点, 见 cloudShowParams)
// (#2908) dome 周期块进度 0..64 (文件作用域: cloud_diag 节奏诊断消费)
static int s_domeBlock = 0;
// (#2908 节奏根修 v4) crossfade 揭示分母 = wall-clock **本轮实测周期** (时间
// 均滑; 轮换处先更新 s_cycleDur 再取值): 任意预算档揭示率恒等于真实烘焙节
// 拍; 轮换不等 blend (Δz≈0.053 下截断不可见) → 无锁死无振荡。历史病理链:
// v0 min(cycTgt×1.05) 钳制 → 预算拉伸周期下 2.3 倍速+55% 冻结; v1 块进度
// → 帧级 ±40% 速率闪烁; v2 上轮实测分母+rotHold → 滑条瞬变冻结-反弹振荡。
// 分母恒 ≈ 周期 → blend 恰在轮换前后完成 = 连续 (残差截断 ≤ (1−f)·Δz)。
static double s_blendDur = 0.53;
static bool s_liveDirtyAny = false;   // 本帧脏区 live 直写发生 (合成端 override 门控)
// (#2865) 「dome 烘焙为空」内容镜像 (逐纹理, 轮换时随 3 纹理环滚动):
// 合成裁剪/门控建立在 **实际烘进纹理的 coverage** 上, 不再用实时滑条阈值 —
// 旧 cov<=0.003 实时判定在覆盖率下调瞬间把仍含云的 show/prev 整段跳过 =
// 云层整体消失 (风主#14335①)。prev/show 双空才允许裁剪 (crossfade 期间不切)。
static bool s_showBakedEmpty = false, s_prevBakedEmpty = false;
static double s_shapeEditT = -1.0;    // 最近一次云形参数突变时刻 (裁剪稳定窗基准)
// (#2865) stamp 命中的 dome 块位图 (8×8=64 块) — show 上按块即时重 march:
// 笔迹/驱散当帧可见 (#2804/#13987、#14288 语义) 且与周期块**同参数同风补偿**
// → 不存在任意像素矩形窗口的边界台阶。位图有效期 ≈live 窗 (2.2×周期)。
// (#2872) 两处根修:
//   ① 旧 s_domeDoneMask 一次性锁存 — 命中块只重 march 一次, 之后该块的笔迹
//      幅/年龄冻结, 而相邻块在各自时刻烘焙 → show 内各块笔迹浓淡不同 =
//      直线块边界 (风主#14445「块边界没对齐、更新不及时」)。改: 位图每帧由
//      足迹环**重建** (=材质当前显示位置的命中块), 脏块每帧随材质刷新。
//   ② 旧只在 stamp 当帧标脏, 材质随风平流 (0.6·wind) 漂入未标脏块后无人刷新
//      → 要等整周期才出现。改: 足迹按 march 采样同源的风补偿偏移逐帧投影。
static uint64_t s_domeDirtyMask = 0;
static double s_domeDirtyUntilT = -1.0;
// (#2873) show 纹理需用 **live 光照** 重 march 的块位图 (8×8=64 块)。
// 太阳/月相/浊度/云色变更 → 置满; frame() **单帧整幅爆刷** (风主令#14446①:
// 旧按份额逐块刷 → 相邻块明暗基不同步 ΔL≈25 = 自左至右块状递次更新硬边界),
// 形态冻结、全块同参数同帧 → 零边界; 刷完锁存 s_showSnap 光照字段=live。
static uint64_t s_lightMask = 0;
// (#2872) dome RT 重建 (画质档变/首次创建) 后置位 — frame()  dome 段消费并
// **整周期原子复位** (块进度/时基/crossfade/位图/空闲锁), 否则新纹理已清零
// 而块进度续跑 → 一轮"完成"后 show 只有尾部几块有云 = 启动分块显现硬边界。
static bool s_domeCycleResetPending = true;
// (#2872) 笔迹足迹环 — 每帧重建脏块位图的输入 (链式竖向跨度 + 风漂补偿)
struct TrailFoot {
    float dx, dz;    // 驱散链场坐标 (κ压缩方向域 c)
    float gx, gz;    // 生成链场坐标 (层中平面交点世界 XZ; 无生成 stamp 时同 dx,dz)
    float gy;        // 生成 stamp 高度 (层中 y)
    float dAng;      // 角半径 (rad) — 屏幕等粗折算
    float rG;        // 生成足迹半径 (米, lM)
    float yA, yB;    // 竖向跨度 (云底→柱顶/层顶)
    double tDep;     // platformGetTime 沉积时刻
};
static TrailFoot s_trailFoot[256];
static int s_trailFootN = 0;      // 环形写入计数 (累计, 取模定位)
static double s_trailFootNextT = -1.0;   // 位图重建节流时刻
static double s_trailMarchNextT = -1.0;  // (#2872) 无 stamp 尾程整批刷新节流时刻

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
// #2793 星座连线 GPU 数据 (风主令#13708: 纯GPU渲染 + 500fps 性能令):
//   CPU 每帧投影一次 (Rᵀ·sd→uv, skyDirToScreen 同式) → 段表 + tile 二级
//   CSR 索引; 像素着色器只查本瓦片线段 (零全表扫描/零超越函数, 非连线
//   像素仅 1 次 CSR load)。t14/t15/t16:
//   conSeg[i*2]  = float4(uvA.xy, 0, 0)  conSeg[i*2+1] = float4(uvB.xy, fade, 0)
//   conTile[0]   = (gx, gy);  conTile[1+t] = tile t 的 (start, count)
//   conRef[j]    = 段索引
static ID3D11Buffer* s_conSegBuf = nullptr;
static ID3D11ShaderResourceView* s_conSegSrv = nullptr;
static ID3D11Buffer* s_conTileBuf = nullptr;
static ID3D11ShaderResourceView* s_conTileSrv = nullptr;
static ID3D11Buffer* s_conRefBuf = nullptr;
static ID3D11ShaderResourceView* s_conRefSrv = nullptr;
static const int kConRefMax = 24576;   // 引用表容量 (超出的段丢弃, 渐退化)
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

// (#3082) 微星表生成异步化: 1.31M 星 (mt19937×6 + 每星 6 个超越函数 +
// 131 万元素 sort + 42MB 上传) 单线程 ≈320ms — 旧版在 sky 首帧主线程同步
// 生成 = 328ms SLOW帧 (风主红线#15624: 开图期任何帧≤50ms)。改后台线程
// 生成 + mainThreadPost 主线程 Create* (#2217/#2228 铁律, 同 bakeCloudNoise
// 模式)。就绪前 t8/t9 绑**星表占位** (srvs[] 绑定点格式兼容 float4/uint2;
// 占位桶读出星表 con 值 → sd.w≥1 被 rankGate 滤 / con=0 → pow(0,3)=0 亮度
// = 零可见副作用, 微星海晚 ~0.3s 渐现, 亮星/银河不受影响)。
static std::atomic<bool> s_microInflight{false};
static void ensureMicroBuf() {
    if (s_microSrv || !g_dx11.device) return;
    bool idle = false;
    if (!s_microInflight.compare_exchange_strong(idle, true)) return;
    std::thread([] {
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
        auto dataPtr = std::make_shared<std::vector<float>>(std::move(data));
        auto cellPtr = std::make_shared<std::vector<uint32_t>>(std::move(cell2));
        fcc::mainThreadPost([dataPtr, cellPtr] {
            if (!g_dx11.device || s_microSrv) {
                s_microInflight.store(false);
                return;
            }
            D3D11_BUFFER_DESC bd = {};
            bd.Usage = D3D11_USAGE_IMMUTABLE;
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
            sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            bd.ByteWidth = (UINT)(dataPtr->size() * sizeof(float));
            D3D11_SUBRESOURCE_DATA srd = { dataPtr->data(), 0, 0 };
            if (FAILED(g_dx11.device->CreateBuffer(&bd, &srd, &s_microBuf))) {
                s_microInflight.store(false);
                return;
            }
            sv.Buffer.NumElements = (UINT)(dataPtr->size() / 4);
            g_dx11.device->CreateShaderResourceView(s_microBuf, &sv, &s_microSrv);
            bd.ByteWidth = (UINT)(cellPtr->size() * sizeof(uint32_t));
            srd = { cellPtr->data(), 0, 0 };
            if (FAILED(g_dx11.device->CreateBuffer(&bd, &srd, &s_microCellBuf))) {
                s_microInflight.store(false);
                return;
            }
            sv.Format = DXGI_FORMAT_R32G32_UINT;
            sv.Buffer.NumElements = (UINT)(cellPtr->size() / 2);
            g_dx11.device->CreateShaderResourceView(s_microCellBuf, &sv,
                                                    &s_microCellSrv);
            s_microInflight.store(false);
        });
    }).detach();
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

// ── #2793 88星座数据 (IAU 1928 体系, 面积序; 中英名+归属+连线;
// 生成: temp/gen_star_hyg.py ← hygdata_v41.csv + 八十八星座.html。
// 星表本体 kStars (Yale BSC 9069) 保持不动 — 仅补充元数据 ──
struct ConDef { const char* zh, *en, *abbr; };
static const ConDef kCons[] = {
#include "sky_con_names.inc"
};
// 原星表逐星星座 idx (88星座序=上表; 255=无归属) — starBuf 伴生数据
static const unsigned char kStarCon[] = {
#include "sky_con_idx.inc"
};
// 命名亮星 (原表内星, mag<3.0; hover 即时信息; zh=i18n key, en=回退)
struct NamedStar { float raH, dec, mag; const char* zh, *en; unsigned char con; };
static const NamedStar kNamedStars[] = {
#include "sky_named_stars.inc"
};
// kStars idx → kNamedStars idx (0xFFFF=无) — hover 文本/无星座星英文名
static const unsigned short kStarNamed[] = {
#include "sky_named_map.inc"
};
// 星座连线 (骨架星 MST ≤12节点/星座, 边≤30°; 端点=kStars 索引)
struct ConLine { unsigned char con; unsigned short a, b; };
static const ConLine kConLines[] = {
#include "sky_con_lines.inc"
};
// 行星名 (kPlanets 顺序: 金/火/木/土)
static const char* kPlanetNamesZh[4] = { "金星", "火星", "木星", "土星" };
static const char* kPlanetNamesEn[4] = { "Venus", "Mars", "Jupiter", "Saturn" };

// ── #2762 天体交互帧快照 (frame() 每帧填充; 命中测试消费) ──
struct SkyHitSnap {
    bool valid = false;
    ImageXform xf;
    float horizonV = 0.5f, fovV = 1.0f;
    float rot[3][3] = {};                 // 天球旋转矩阵 (Ru·A·M0)
    float sunDir[3] = {}, moonDir[3] = {};
    float planetDir[4][3] = {};
    float dayF = 1.0f, starInt = 1.0f;
};
static SkyHitSnap s_hit;

// #2793 悬停状态 (input_handler setAstroHover 每帧写入; frame CB / overlay 消费)
static int s_astroHoverCon = 0;                 // 0=无, 1..88=星座idx+1 (行星=0)
static bool s_astroHoverOn = false;
static float s_astroHoverX = -1e9f, s_astroHoverY = -1e9f;   // 鼠标屏幕px
static char s_astroHoverText[192] = {};         // 本地化名称文本
// #2793 全星座显示模式 (Alt+C; env weather.constellationShowAll 可RPC控)
static std::atomic<bool> s_showAllCons{false};

// #2793 世界方向 → 星点显示亮度增量 (0..1; 与 ps_sky.hlsl 全链同式):
// L=星点线性峰值; bg≈天空背景 (dayF 参数化拟合); 增量=tonemap(bg+L)-
// tonemap(bg) = 星点实际可见贡献 (hover 门控/全显标签门控共用)
static float astroRenderDisp(float amp, const float wd[3]) {
    const weather::Params& p = weather::params();
    float brightK = (std::min)(s_hit.starInt, 1.0f);
    float night = 1.0f - s_hit.dayF;
    float hExt = 0.22f + 0.78f * (std::max)(0.0f,
                   1.0f - expf(-(std::max)(wd[1], 0.0f) * 3.2f));
    float aExt = weather::astroVisibility(p.turbidity, wd[1]);
    float L = 1.15f * amp * brightK * night * night * hExt * aExt;
    float bg = 0.01f + 1.2f * powf(s_hit.dayF, 2.2f);
    auto tone = [](float v) -> float {
        float a = v * (2.51f * v + 0.03f) / (v * (2.43f * v + 0.59f) + 0.14f);
        return powf((std::max)(a, 0.0f), 1.0f / 2.2f);
    };
    return tone(bg + L * p.exposure) - tone(bg);
}
// #2793 星等→HDR强度 amp (ps_sky.hlsl 同式; hitTest/overlay 共用)
static float astroAmpOf(float mag) {
    return (mag < 2.5f)
        ? 18.0f * exp2f(-mag * 0.475f)
        : 18.0f * exp2f(-2.5f * 0.475f) * exp2f(-(mag - 2.5f) * 1.176f);
}

// i18n 标准接口查询: 当前语言有词条→译文; 缺失→非中文语言回退英文
// (风主令: 天体名只支持中英, 不支持的语言显示英文; 语言包扩展加词条即生效)
static std::string astroNameText(const char* zhKey, const char* enFallback) {
    if (!zhKey || !zhKey[0]) return enFallback;   // 无中文名(bayer星) → 英文
    I18n& i18n = I18n::instance();
    if (i18n.hasTranslation(zhKey)) return i18n.trs(zhKey);
    if (i18n.currentLanguageCode() == "zh_CN") return zhKey;   // 中文=key 本身
    return enFallback;
}

// 方向 → 图片 UV → 屏幕 DX px (与 cloudXZToScreen 尾段同式)
static bool skyDirToScreen(const float d[3], const SkyHitSnap& s,
                           float& px, float& py) {
    float asp = s.xf.dw / (std::max)(s.xf.dh, 1e-4f);
    float fovH = 2.0f * atanf(tanf(s.fovV * 0.5f) * (std::max)(asp, 1e-4f));
    float yaw = atan2f(d[0], d[2]);
    float pitch = asinf((std::max)(-1.0f, (std::min)(1.0f, d[1])));
    float u = 0.5f + yaw / fovH;
    float v = s.horizonV - pitch / s.fovV;
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return false;
    float lx = (u - 0.5f) * s.xf.dw, ly = (v - 0.5f) * s.xf.dh;
    px = s.xf.cx + s.xf.cosR * lx - s.xf.sinR * ly;
    py = s.xf.cy + s.xf.sinR * lx + s.xf.cosR * ly;
    return true;
}

static void ensureStarBuf();

// #2793 GPU starBuf 同源锚定方向快照 (kStars 索引序; ensureStarBuf 填充)
static std::vector<float> s_starDirSnap;

static void ensureStarBuf() {
    if (s_starSrv || !g_dx11.device) return;
    const int n = sizeof(kStars) / sizeof(kStars[0]);
    // #2793 星座标注表与星表本体严格等长 (生成器保证)
    static_assert(sizeof(kStarCon) == sizeof(kStars) / sizeof(kStars[0]),
                  "kStarCon must match kStars row count");
    struct SS { float d[3]; float mag, r, g, b; int cell; unsigned char con; };
    std::vector<SS> stars(n);
    // #2793 (风主令: 连线用"获取"星位置, 不重算): kStars 索引序锚定方向
    // 快照 — GPU starBuf 同一份数据源; projStar/hitTest 直接消费, 与
    // GPU 渲染位置分毫不差 (消除任何重算链分裂可能)
    s_starDirSnap.clear();
    s_starDirSnap.reserve((size_t)n * 3);
    for (int i = 0; i < n; i++) {
        const StarDef& s = kStars[i];
        stars[i].con = kStarCon[i];
        float ra = s.raH * 3.14159265f / 12.0f;
        float dec = s.dec * 3.14159265f / 180.0f;
        float cd = cosf(dec);
        // 赤道系: x=cos(dec)cos(ra), y=cos(dec)sin(ra), z=sin(dec)
        float ex = cd * cosf(ra), ey = cd * sinf(ra), ez = sinf(dec);
        // 风格化锚定: T_eq 把猎户群送入画面可见带
        stars[i].d[0] = kStarAlign[0][0] * ex + kStarAlign[0][1] * ey + kStarAlign[0][2] * ez;
        stars[i].d[1] = kStarAlign[1][0] * ex + kStarAlign[1][1] * ey + kStarAlign[1][2] * ez;
        stars[i].d[2] = kStarAlign[2][0] * ex + kStarAlign[2][1] * ey + kStarAlign[2][2] * ez;
        s_starDirSnap.push_back(stars[i].d[0]);
        s_starDirSnap.push_back(stars[i].d[1]);
        s_starDirSnap.push_back(stars[i].d[2]);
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
        data.push_back(s.b);    // #2793 w=星座idx+1 (0=无归属, 1..88)
        data.push_back(s.con < 88 ? (float)(s.con + 1) : 0.0f);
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
    // #2793 星座连线 GPU 数据 (t14/t15/t16 动态缓冲) 见 fillConLineGPU —
    // 每帧 CPU 投影填充 (风主令#13708: 500fps — 零逐像素全表扫描)
}

// #2793 (风主令: 获取星位置, 不重算): kStars 索引 → GPU starBuf 同源锚定方向
// (ensureStarBuf 快照 s_starDirSnap; 未初始化返回 false)
static bool starAnchoredDir(int idx, const float** d3) {
    if (s_starDirSnap.empty() || idx < 0 ||
        (size_t)idx * 3 + 2 >= s_starDirSnap.size())
        return false;
    *d3 = s_starDirSnap.data() + (size_t)idx * 3;
    return true;
}

// ── #2793 星座连线 GPU 数据每帧填充 (#13708 性能令: 500fps —
//    CPU 每帧投影一次 Rᵀ·sd→uv (与星点渲染/连线像素同式), 段表 + tile
//    CSR 上传; 像素着色器只遍历本瓦片线段。lineCon: 0=关, 1..88=hover
//    单星座, 999=全显 — 全显时 hover 不清连线 (#13708-5) ──
static void fillConLineGPU(float lineCon, const float R[3][3],
                           float dispW, float dispH) {
    if (lineCon < 0.5f || !g_dx11.device || !g_dx11.context ||
        s_starDirSnap.empty())
        return;
    const int nL = (int)(sizeof(kConLines) / sizeof(kConLines[0]));
    const int nStar = (int)(sizeof(kStars) / sizeof(kStars[0]));
    // 动态缓冲一次创建 (容量=全量上界)
    if (!s_conSegSrv) {
        D3D11_BUFFER_DESC bd = {};
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        auto mk = [&](ID3D11Buffer** buf, ID3D11ShaderResourceView** srv,
                      UINT bytes, DXGI_FORMAT fmt) {
            bd.ByteWidth = bytes;
            if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, buf))) return;
            sv.Format = fmt;
            sv.Buffer.NumElements = bytes / (fmt == DXGI_FORMAT_R32_UINT ? 4u
                                   : fmt == DXGI_FORMAT_R32G32_UINT ? 8u : 16u);
            g_dx11.device->CreateShaderResourceView(*buf, &sv, srv);
        };
        mk(&s_conSegBuf, &s_conSegSrv,
           (UINT)(nL * 2 * 16), DXGI_FORMAT_R32G32B32A32_FLOAT);
        mk(&s_conTileBuf, &s_conTileSrv,
           (UINT)((1 + 96 * 96) * 8), DXGI_FORMAT_R32G32_UINT);
        mk(&s_conRefBuf, &s_conRefSrv,
           (UINT)(kConRefMax * 4), DXGI_FORMAT_R32_UINT);
        if (!s_conSegSrv || !s_conTileSrv || !s_conRefSrv) return;
    }
    // 端点投影 (wd=Rᵀ·sd → uv; fade=星等可见度×夜视, 同 shader 语义)
    const float night2 = (1.0f - s_hit.dayF) * (1.0f - s_hit.dayF);
    const float asp = dispW / (std::max)(dispH, 1e-4f);
    const float fovH = 2.0f * atanf(tanf(s_hit.fovV * 0.5f) * (std::max)(asp, 1e-4f));
    struct Seg { float ua, va, ub, vb, fade; };
    static std::vector<Seg> segs;
    segs.clear();
    auto proj = [&](int si, float& u, float& v, float& fade) -> bool {
        if (si < 0 || si >= nStar) return false;
        const float* sd = nullptr;
        if (!starAnchoredDir(si, &sd)) return false;
        float wd[3];
        for (int i = 0; i < 3; i++)
            wd[i] = R[0][i] * sd[0] + R[1][i] * sd[1] + R[2][i] * sd[2];
        u = 0.5f + atan2f(wd[0], wd[2]) / fovH;
        v = s_hit.horizonV -
            asinf((std::max)(-1.0f, (std::min)(1.0f, wd[1]))) / s_hit.fovV;
        float hE = 0.22f + 0.78f * (std::max)(0.0f,
                       1.0f - expf(-(std::max)(wd[1], 0.0f) * 3.2f));
        fade = (std::max)(0.0f, (std::min)(1.0f,
                   astroAmpOf(kStars[si].mag) * hE * night2 / 3.0f));
        return true;
    };
    const int onlyCon = (lineCon > 88.5f) ? -1 : (int)(lineCon - 0.5f);
    for (int i = 0; i < nL; i++) {
        const ConLine& L = kConLines[i];
        if (onlyCon >= 0 && (int)L.con != onlyCon) continue;
        float ua, va, fa, ub, vb, fb;
        if (!proj(L.a, ua, va, fa) || !proj(L.b, ub, vb, fb)) continue;
        // 两端点都屏内才画 (#13708-4 横线根修: 两端在图外的段其[0,1]区间
        // 横穿全图 = 贯穿横线; 旧 CPU 版同语义 — 风主认可观感基线)
        if (ua < 0.0f || ua > 1.0f || va < 0.0f || va > 1.0f ||
            ub < 0.0f || ub > 1.0f || vb < 0.0f || vb > 1.0f)
            continue;
        float fade = fa * fb;
        // 0.05: 暗星(≈mag>4.5)连接段不画 — 星点本就不可见, 连线到"空白"
        // 是观感噪声 (同时降段密度, 32px 细tile每tile均段更少)
        if (fade < 0.05f) continue;
        segs.push_back({ ua, va, ub, vb, fade });
    }
    // tile 网格: 32px 细格 (#13708-2 性能实测: 128px 粗格下密集星座tile
    // 平均~37段/像素遍历 = 连线+2.2ms; 32px → 段散开~2段/tile ≈ +0.2ms)
    const int gx = (std::max)(1, (std::min)(96, (int)(dispW / 32.0f)));
    const int gy = (std::max)(1, (std::min)(96, (int)(dispH / 32.0f)));
    const float padU = 3.0f / (std::max)(dispW, 1.0f);
    const float padV = 3.0f / (std::max)(dispH, 1.0f);
    static std::vector<uint32_t> cnt, start, refs;
    cnt.assign((size_t)gx * gy, 0);
    start.assign((size_t)gx * gy + 1, 0);
    refs.clear();
    struct Bin { int x0, x1, y0, y1; };
    static std::vector<Bin> bins;
    bins.clear();
    int totalRefs = 0;
    for (const Seg& s : segs) {
        float mnx = (std::max)(0.0f, (std::min)(s.ua, s.ub) - padU);
        float mxx = (std::min)(1.0f, (std::max)(s.ua, s.ub) + padU);
        float mny = (std::max)(0.0f, (std::min)(s.va, s.vb) - padV);
        float mxy = (std::min)(1.0f, (std::max)(s.va, s.vb) + padV);
        if (mxx < mnx || mxy < mny) continue;
        Bin b{ (int)floorf(mnx * gx), (int)floorf(mxx * gx),
               (int)floorf(mny * gy), (int)floorf(mxy * gy) };
        b.x0 = (std::max)(0, b.x0); b.x1 = (std::min)(gx - 1, b.x1);
        b.y0 = (std::max)(0, b.y0); b.y1 = (std::min)(gy - 1, b.y1);
        int nT = (b.x1 - b.x0 + 1) * (b.y1 - b.y0 + 1);
        if (totalRefs + nT > kConRefMax) continue;   // 容量保护: 超量段丢弃
        totalRefs += nT;
        bins.push_back(b);
        for (int y = b.y0; y <= b.y1; y++)
            for (int x = b.x0; x <= b.x1; x++) cnt[(size_t)y * gx + x]++;
    }
    for (int i = 0; i < gx * gy; i++)
        start[(size_t)i + 1] = start[(size_t)i] + cnt[i];
    static std::vector<uint32_t> cur;
    cur.assign(start.begin(), start.end() - 1);
    refs.resize((size_t)totalRefs);
    for (size_t si = 0; si < segs.size(); si++) {
        const Bin& b = bins[si];
        for (int y = b.y0; y <= b.y1; y++)
            for (int x = b.x0; x <= b.x1; x++)
                refs[cur[(size_t)y * gx + x]++] = (uint32_t)si;
    }
    // 上传 (DISCARD; 未用尾部=陈旧数据, shader 只读 CSR 覆盖范围)
    D3D11_MAPPED_SUBRESOURCE mr = {};
    if (SUCCEEDED(g_dx11.context->Map(s_conSegBuf, 0, D3D11_MAP_WRITE_DISCARD,
                                      0, &mr))) {
        float* dst = (float*)mr.pData;
        for (size_t i = 0; i < segs.size(); i++) {
            float* d = dst + i * 8;
            d[0] = segs[i].ua; d[1] = segs[i].va; d[2] = 0.0f; d[3] = 0.0f;
            d[4] = segs[i].ub; d[5] = segs[i].vb; d[6] = segs[i].fade;
            d[7] = 0.0f;
        }
        g_dx11.context->Unmap(s_conSegBuf, 0);
    }
    if (SUCCEEDED(g_dx11.context->Map(s_conTileBuf, 0, D3D11_MAP_WRITE_DISCARD,
                                      0, &mr))) {
        uint32_t* dst = (uint32_t*)mr.pData;
        dst[0] = (uint32_t)gx; dst[1] = (uint32_t)gy;
        for (int i = 0; i < gx * gy; i++) {
            dst[2 + i * 2] = start[(size_t)i];
            dst[3 + i * 2] = cnt[(size_t)i];
        }
        g_dx11.context->Unmap(s_conTileBuf, 0);
    }
    if (SUCCEEDED(g_dx11.context->Map(s_conRefBuf, 0, D3D11_MAP_WRITE_DISCARD,
                                      0, &mr))) {
        if (!refs.empty())
            memcpy(mr.pData, refs.data(), refs.size() * sizeof(uint32_t));
        g_dx11.context->Unmap(s_conRefBuf, 0);
    }
}

bool ensureShaders() {
    // #10138 热重载查询化: 主线程不做 D3DCompile(ps_clouds 冷编译实测
    // 可达5s=UI卡死根因; 报错时每帧重试失败编译更糟)。有可用shader→直接
    // 渲染(后台重建期间旧版继续出图); 无→派发后台首编, 完成前跳过天空pass。
    if (s_vs && s_psClouds && s_psSky) return true;
    kickBgCompile();
    return false;
}

// ── (#3082 W) 天气场烘焙纹理 (512² R16G16F: r=cloudType g=wb) ──
// march 每视步 weatherAt (~6次 fbm × 最多216视步) 是单块 GPU 成本主项; 天气场
// 输入全部取自冻结快照 CB (time/morph/wind/coverage/base/thick) → 烘焙与同周期
// 各块严格同源 (特征尺度 6km ≫ texel ~160m, 仅滤波差异, 零画质语义漂移)。
static const int kWeatherRes = 512;
static ID3D11Texture2D* s_weatherTex = nullptr;
static ID3D11ShaderResourceView* s_weatherSrv = nullptr;
static ID3D11RenderTargetView* s_weatherRtv = nullptr;
static float s_weatherSig[7] = { 0, 0, 0, 0, 0, 0, 0 };   // 已烘焙输入签名
static bool s_weatherValid = false;

void destroyCloudRT() {
    for (int i = 0; i < 3; i++) {
        SAFE_RELEASE(s_dome[i].srvMip);
        SAFE_RELEASE(s_dome[i].srv);
        SAFE_RELEASE(s_dome[i].rtv);
        SAFE_RELEASE(s_dome[i].tex);
    }
    // (#3139十轮) 低频 hEff 场资源 (入队中的读回随 staging 一并作废)
    SAFE_RELEASE(s_hEffSrv);
    SAFE_RELEASE(s_hEffTex);
    SAFE_RELEASE(s_hStage);
    s_hEffPend = 0;
    s_hEffValid = false;
    // (#3082 W) dome 重建/画质换档 → 天气场签名作废 (下次 march 按新 CB 重烘)
    SAFE_RELEASE(s_weatherSrv);
    SAFE_RELEASE(s_weatherRtv);
    SAFE_RELEASE(s_weatherTex);
    s_weatherValid = false;
    s_cloudW = s_cloudH = 0;
    s_domeWrite = 0; s_domeShow = -1; s_domePrev = -1; s_domeReady = false;
    // (#2872) 纹理已清零, 块进度/时基/位图必须整周期原子复位 (frame() dome 段
    // 消费): 旧只清 show/prev/ready, s_domeBlock 续跑 → 重建发生在周期中途
    // (启动期自适应画质抖动必然触发) 时一轮"完成"后 show 只有尾部若干块有云,
    // 其余=空 → 云按 8×8 网格逐块填出 = 启动分块显现硬边界 (风主#14443)。
    s_domeCycleResetPending = true;
}

// (#3072③) 天空画质 A/B 运行时覆盖 (env, 0=按档位默认): dome 边长 / march 步进 —
// 低中档天空发糊候选项, 不重编译即可逐档实测归属
static float s_abDome = 0.0f;
static float s_abSteps = 0.0f;
// (#3072③) scissor A/B: 外扩倍数(0=1.0) / >0.5=关闭天空 bbox 裁切(全屏执行) —
// 用于区分"外扩不足"与"bbox 内外内容本身不连续(#2341/#10974 同族)"
static float s_abMarginK = 0.0f;
static float s_abNoScissor = 0.0f;
static void registerSkyAbEnv() {
    static bool done = false;
    if (done) return;
    done = true;
    Env::instance().registerFloat(
        "sky.abDome", [] { return s_abDome; },
        [](double v) { s_abDome = (float)v; },
        "#3072 dome RT边长A/B覆盖(0=按档位: 低512/中768/高1536)");
    Env::instance().registerFloat(
        "sky.abSteps", [] { return s_abSteps; },
        [](double v) { s_abSteps = (float)v; },
        "#3072 天空march步进A/B覆盖(0=按档位: 低12/中12/高72, 向光步同比折算)");
    Env::instance().registerFloat(
        "sky.abMarginK", [] { return s_abMarginK; },
        [](double v) { s_abMarginK = (float)v; },
        "#3072 天空scissor外扩倍数A/B(0=1.0; 2/4...=倍增, 看暗线是否随外扩消退)");
    Env::instance().registerFloat(
        "sky.abNoScissor", [] { return s_abNoScissor; },
        [](double v) { s_abNoScissor = (float)v; },
        "#3072 >0.5=关闭天空bbox scissor(全屏执行)A/B: 暗线消失⇒属bbox内外内容不连续");
}

// (#3072③) 天空合成 bbox scissor + 场景光照 env 只读诊断: 暗线屏幕行若等于
// sky.scY+sky.scH (合成 bbox 底边) → 归属 scissor 边缘内容不连续(#2341/#10974 同族)
static int s_diagSc[4] = {0, 0, 0, 0};
static float s_diagLightInfl = 0.0f;
static void registerSkyDiagEnv() {
    static bool done = false;
    if (done) return;
    done = true;
    Env::instance().registerFloat("sky.scX", [] { return (float)s_diagSc[0]; }, nullptr,
                                  "#3072 天空合成scissor X(px; -1=全屏/未裁)");
    Env::instance().registerFloat("sky.scY", [] { return (float)s_diagSc[1]; }, nullptr,
                                  "#3072 天空合成scissor Y(px)");
    Env::instance().registerFloat("sky.scW", [] { return (float)s_diagSc[2]; }, nullptr,
                                  "#3072 天空合成scissor 宽(px)");
    Env::instance().registerFloat("sky.scH", [] { return (float)s_diagSc[3]; }, nullptr,
                                  "#3072 天空合成scissor 高(px) — scY+scH=合成bbox底边行");
    Env::instance().registerFloat("sky.lightInfl", [] { return s_diagLightInfl; }, nullptr,
                                  "#3072 场景光照影响当前值(ps_light 门控 >0.001 才跑)");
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
    //   Low 512 (×0.44) / Mid 768 (march 像素+显存 ×0.44, 原与 High
    //   同 1152 = 中档云精细度/成本与高档无差异的根因)。
    //   dome texel 角分辨率直接决定云形精细度 — 合成端上采样采样质量
    //   联动见 ps_sky (中低档双线性)。
    // (#2807 P0画质: 风主令#13769 云层/生成云"模糊+锯齿"根因) High
    //   1152→1536: 4K 屏可见带 texel 3.33px→2.5px, 云边/生成云带格子感
    //   等比减弱; 成本=块面积×1.78, 但稳态 dome 轮换 ~1 块/帧 (want 驱动,
    //   cap=3 仅峰值), sky pass 实测增量有限 (见 E2E 验证)。
    const int m = (int)aq::effectiveMode();
    // (#2917) High 1536 恢复: #2908 曾为 e=1 拉满档预算降 768 (块成本
    // ×0.44), 但 dome 承载 march 全部形态/侵蚀细节 (散射基), 角分辨率
    // =云清晰度上限 — 768² 掠射带 texel≈5~15 屏幕px, 合成端 B-spline
    // 只能把块状感平滑成整体糊 =「高特效云层非常模糊」(风主#14819 裁定
    // 不达标, 即 #2908 注释预留的回退行)。代价: e=1 拉满档块预算 12ms
    // →march ~720ms/s (~57fps, #2873 预算制保证占比有界不螺旋, 延时摄影
    // 模式专属); 稳态默认档 (e≤0.05, 周期 0.9s 封顶) 仅 ~128ms/s, 帧
    // 率影响 <5%。
    const int kDome = (s_abDome > 0.f)  ? (int)s_abDome        // (#3072③) env A/B
                      : (m == (int)aq::Mode::Low) ? 512
                      : (m == (int)aq::Mode::Mid) ? 768 : 1536;
    if (s_dome[0].tex && s_cloudW == kDome && s_cloudH == kDome)
        return true;
    destroyCloudRT();
    s_cloudW = kDome;
    s_cloudH = kDome;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)s_cloudW;
    td.Height = (UINT)s_cloudH;
    td.MipLevels = 8;   // (#3139十轮) 低频 hEff 场数据源: 轮换后 GenerateMips
                        // 全链重生成 (march 块只写 mip0; 写入后链内 mip 即时
                        // 失效 — 读回点固定在轮换帧=64 块全部完成的瞬间)
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;   // (#3139十轮) GenerateMips 必需
    for (int i = 0; i < 3; i++) {
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_dome[i].tex)))
            return false;
        g_dx11.device->CreateRenderTargetView(s_dome[i].tex, nullptr, &s_dome[i].rtv);
        // RTV 只绑 mip0 (march 块写; 轮换后 GenerateMips 从 mip0 重生成全链)
        // (#3139十轮) .srv 限 mip0: 合成端 .Sample LOD>0 也只读 mip0 (与
        // 旧 MipLevels=1 行为逐位一致); srvMip 全链视图仅供 GenerateMips。
        D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = td.Format;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MostDetailedMip = 0;
        sv.Texture2D.MipLevels = 1;
        g_dx11.device->CreateShaderResourceView(s_dome[i].tex, &sv, &s_dome[i].srv);
        g_dx11.device->CreateShaderResourceView(s_dome[i].tex, nullptr,
                                                &s_dome[i].srvMip);
        if (!s_dome[i].rtv || !s_dome[i].srv || !s_dome[i].srvMip) return false;
        // 创建即清零 — 默认池纹理=显存垃圾, 快照未完成期合成采样会读到
        if (s_dome[i].rtv) {
            g_dx11.context->OMSetRenderTargets(1, &s_dome[i].rtv, nullptr);
            const float zero[4] = {0, 0, 0, 0};
            g_dx11.context->ClearRenderTargetView(s_dome[i].rtv, zero);
        }
    }
    // (#3139十轮) 低频 hEff 场纹理 (96×96 R32F, t20) + staging 读回:
    // 每周期轮换帧从 dome show mip 降采样读回 g/b → hf=b/(g+b) 低频化 →
    // hEff 下传。texel≈360m ≫ 43m 域平移 → 跨域稳定(轮换跳变<10m 不可辨),
    // 修正保留体积误差的云团级主成分 (per-pixel c0 查询跳 400m=光影层
    // 抖动根因, 探针 cloud_probe 实测)。初始填 0 → shader 回退中面锚。
    {
        SAFE_RELEASE(s_hEffSrv);
        SAFE_RELEASE(s_hEffTex);
        D3D11_TEXTURE2D_DESC th = {};
        th.Width = kHEffN; th.Height = kHEffN;
        th.MipLevels = 1; th.ArraySize = 1;
        th.Format = DXGI_FORMAT_R32_FLOAT;
        th.SampleDesc.Count = 1; th.Usage = D3D11_USAGE_DEFAULT;
        th.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&th, nullptr, &s_hEffTex)))
            return false;
        g_dx11.device->CreateShaderResourceView(s_hEffTex, nullptr, &s_hEffSrv);
        if (!s_hEffSrv) return false;
        static float zeroInit[kHEffN * kHEffN] = { 0.0f };
        g_dx11.context->UpdateSubresource(s_hEffTex, 0, nullptr, zeroInit,
                                          kHEffN * sizeof(float), 0);
        // staging: 读回 dome mip 级 (尺寸 = s_cloudW>>mipIdx, RGBA16F)
        SAFE_RELEASE(s_hStage);
        D3D11_TEXTURE2D_DESC ts = {};
        ts.Width = s_cloudW; ts.Height = s_cloudH;
        ts.MipLevels = 1; ts.ArraySize = 1;
        ts.Format = td.Format;
        ts.SampleDesc.Count = 1; ts.Usage = D3D11_USAGE_STAGING;
        ts.BindFlags = 0; ts.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_dx11.device->CreateTexture2D(&ts, nullptr, &s_hStage)))
            return false;
        s_hEffValid = false;
    }
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}

// (#3139十轮) 轮换帧入队低频 hEff 场读回: dome show GenerateMips 全链 →
// mip 级拷 staging (纯 GPU 排队)。读回/下传延迟 3 帧 (pumpHEffField):
// Map(READ) 若在轮换帧同步执行 = CPU 等 GPU 队列排空 (本轮 8 march 块
// 10-30ms) = 4Hz 帧 hitch (与所修抖动同频, 必避); 3 帧后队列早已越过拷贝
// 点, Map 即时返回。GenerateMips 前解绑 RT: 上一 march 块写后仍绑本纹理
// mip0 RTV, 绑定中读写同资源 = D3D11 危害。调用时机 = 轮换瞬间 (64 块
// 全部完成, mip0 完整); GenerateMips 1536²RGBA16F ≈0.3ms。texel≈360m ≫
// 43m 域平移 → 跨域稳定 = 轮换跳变 <10m, 修正体积误差的云团级主成分。
static void updateHEffField() {
    s_hEffPend = 0;
    if (!s_hStage || !s_hEffTex || s_domeShow < 0 || !s_dome[s_domeShow].srvMip)
        return;
    int mipIdx = 0;
    while ((s_cloudW >> (mipIdx + 1)) >= kHEffN) mipIdx++;
    const int mw = (std::max)(1, s_cloudW >> mipIdx);
    const int mh = (std::max)(1, s_cloudH >> mipIdx);
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    g_dx11.context->GenerateMips(s_dome[s_domeShow].srvMip);
    D3D11_BOX box = { 0, 0, 0, (UINT)mw, (UINT)mh, 1 };
    g_dx11.context->CopySubresourceRegion(s_hStage, 0, 0, 0, 0,
                                          s_dome[s_domeShow].tex, mipIdx, &box);
    s_hEffPend = 3;
    // 后续 march 块 drawQuadSub 自行重绑 RT, 无需恢复
}

// (#3139十轮) 每帧泵, 两件事:
// ① 读回到期 (轮换入队 pend 帧后, GPU 队列已越过拷贝点 Map 即时返回):
//    新 show 场读回 → 场对切换 (prev←旧 show) → ramp 相位归零。
// ② 场内容 prev→show 线性 ramp (分母=本周期 dome crossfade 时长)。连续性:
//    pump 切换对时值=prev=旧 show = 上对 ramp 终点; 周期末 ramp 到 show =
//    下对起点 = 全程零跳变 — 场每周期离散更新 50-100m (云缘方向实际演化)
//    直接下传会在更新帧 cduv 跳 → 显示内容跳 = 光影层 4Hz 抖动残余
//    (probe3 实测 aD 跳变帧 100% 对应场更新帧), ramp 化后场演化与 dome
//    crossfade 同节奏连续。ramp 相位滞后 3 帧 (pump 延迟) = 恒定平滑偏移,
//    对 ~100m 级几何修正不可辨。GPU/探针采样 = s_hEffData, 严格同口径。
static void pumpHEffField() {
    if (!s_hEffTex || !g_dx11.context) return;
    // ① 读回到期
    if (s_hEffPend > 0 && s_hStage && --s_hEffPend == 0) {
        // 读回的 mip 级与入队时同一确定性推导 (s_cloudW 周期内不变)
        int mipIdx = 0;
        while ((s_cloudW >> (mipIdx + 1)) >= kHEffN) mipIdx++;
        const int mw = (std::max)(1, s_cloudW >> mipIdx);
        const int mh = (std::max)(1, s_cloudH >> mipIdx);
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(g_dx11.context->Map(s_hStage, 0, D3D11_MAP_READ, 0, &mp))) {
            const unsigned short* px = (const unsigned short*)mp.pData;
            const int pitch = (int)(mp.RowPitch / 2);
            const float baseF = s_showSnap.altitude;
            const float thk = (std::max)(1.0f, s_showSnap.thickness);
            auto gAt = [&](int ix, int iy) {
                return bakeHToF(px[(size_t)iy * pitch + ix * 4 + 1]);
            };
            auto bAt = [&](int ix, int iy) {
                return bakeHToF(px[(size_t)iy * pitch + ix * 4 + 2]);
            };
            // 场对切换: prev←旧 show (首次 prev=show)
            if (s_hEffValid) {
                memcpy(s_hEffPrevF, s_hEffShowF, sizeof(s_hEffPrevF));
            }
            for (int y = 0; y < kHEffN; y++) {
                for (int x = 0; x < kHEffN; x++) {
                    // 96×96 → mip 域 (mw×mh) 双线性
                    float fx = (x + 0.5f) * mw / (float)kHEffN - 0.5f;
                    float fy = (y + 0.5f) * mh / (float)kHEffN - 0.5f;
                    int x0 = (std::max)(0, (std::min)((int)floorf(fx), mw - 1));
                    int y0 = (std::max)(0, (std::min)((int)floorf(fy), mh - 1));
                    int x1 = (std::min)(x0 + 1, mw - 1), y1 = (std::min)(y0 + 1, mh - 1);
                    float gx = (std::max)(0.0f, (std::min)(fx - x0, 1.0f));
                    float gy = (std::max)(0.0f, (std::min)(fy - y0, 1.0f));
                    float g = (gAt(x0, y0) * (1 - gx) + gAt(x1, y0) * gx) * (1 - gy)
                            + (gAt(x0, y1) * (1 - gx) + gAt(x1, y1) * gx) * gy;
                    float b = (bAt(x0, y0) * (1 - gx) + bAt(x1, y0) * gx) * (1 - gy)
                            + (bAt(x0, y1) * (1 - gx) + bAt(x1, y1) * gx) * gy;
                    float sSum = g + b;
                    float hf = (sSum > 1e-4f) ? b / sSum : 0.5f;
                    if (hf < 0.0f) hf = 0.0f; if (hf > 1.0f) hf = 1.0f;
                    s_hEffShowF[y * kHEffN + x] = baseF + hf * thk;
                }
            }
            g_dx11.context->Unmap(s_hStage, 0);
            if (!s_hEffValid) {
                memcpy(s_hEffPrevF, s_hEffShowF, sizeof(s_hEffPrevF));
                s_hEffValid = true;
            }
            // ramp 相位归零: 终点=本周期 crossfade 末 (≈下一 pump), 对切换自洽
            s_hEffBlendT0 = platformGetTime();
            s_hEffBlendDur = (std::max)(0.05f, (float)s_blendDur);
            s_hEffLastA = -1.0f;
        }
    }
    // ② 每帧 ramp 混合 + 下传 (α 饱和后免重传)
    if (s_hEffValid) {
        float a = (float)((platformGetTime() - s_hEffBlendT0) / s_hEffBlendDur);
        if (a < 0.0f) a = 0.0f; if (a > 1.0f) a = 1.0f;
        if (a != s_hEffLastA) {
            s_hEffLastA = a;
            for (int i = 0; i < kHEffN * kHEffN; i++)
                s_hEffData[i] = s_hEffPrevF[i]
                              + (s_hEffShowF[i] - s_hEffPrevF[i]) * a;
            g_dx11.context->UpdateSubresource(s_hEffTex, 0, nullptr, s_hEffData,
                                              kHEffN * sizeof(float), 0);
        }
    }
}

// ── (#2873) 云重光照常量小图 (2×2 RGBA32F) ──
// ps_clouds lightPack pass 输出 atmoSun/ambS/atmoGnd/haze 四个逐帧 uniform
// 光照项, ps_sky t19 消费逐像素实时重光照 → 太阳移动时云光影当帧跟上
// (旧: 光照烘进 dome 分块快照, 要等整周期 march + crossfade ≈0.6s)。
// 光照输入 (sunDir/sunColor/moonI/moonColor/turbidity) + 层几何/密度 (cloudBase/
// cloudThick/coverage/density — cloudGloom/duskGnd 消费) 变更时重绘。
static DomeRT s_cloudLight = { nullptr, nullptr, nullptr, nullptr };
static bool s_lightPackValid = false;    // 已写过至少一次 (SRV 可安全绑定)
static float s_lightPackSig[15] = { 0 }; // 上次打包的输入签名 (光照 + 层几何/密度 —
                                         // #2873①a cloudGloom/duskGnd 依赖 cloudBase/
                                         // farKm/coverage/density/cloudThick, 必须入签)

static bool ensureCloudLightPack() {
    if (s_cloudLight.tex) return true;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 2;
    td.Height = 2;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_cloudLight.tex))) {
        SAFE_RELEASE(s_cloudLight.rtv);
        SAFE_RELEASE(s_cloudLight.srv);
        return false;
    }
    g_dx11.device->CreateRenderTargetView(s_cloudLight.tex, nullptr, &s_cloudLight.rtv);
    g_dx11.device->CreateShaderResourceView(s_cloudLight.tex, nullptr, &s_cloudLight.srv);
    if (!s_cloudLight.rtv || !s_cloudLight.srv) {
        SAFE_RELEASE(s_cloudLight.rtv);
        SAFE_RELEASE(s_cloudLight.srv);
        SAFE_RELEASE(s_cloudLight.tex);
        return false;
    }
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
static int s_skyLoW = 0, s_skyLoH = 0;

static const char* kPSSkyUp() {
    // #2890 银河亮区横线细条纹根修 (风主#14614): 旧=双线性单 Sample,
    // 2× 上采样时屏幕行对 0.75/0.25 与 0.25/0.75 混相邻源行 → 源行亮度
    // 差的一半转屏幕 2px 行交替 = 银河亮区横线细条纹 (亮区源内容行差大
    // → 只在亮区明显; FCC_SKYLO=0 A/B 风主实测确认无条纹)。4-tap
    // B-spline 核 (同 ps_sky cloudTex 上采样基函数 — 云 RT 50% 双线性
    // 2×2 块纹同构同修): 频响在源奈奎斯特 ≈0 → 行交替消除; 16 采样纯
    // 带宽 blit, 相对 ps_sky 省下的 75% 合成成本可忽略。
    return "Texture2D tex : register(t0); SamplerState samp : register(s0);\n"
           "struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
           "float4 main(PS_IN i) : SV_Target {\n"
           "    uint2 d; uint lv; tex.GetDimensions(0, d.x, d.y, lv);\n"
           "    float2 p = i.uv * (float2)d - 0.5;\n"
           "    float2 fl = floor(p); float2 f = p - fl;\n"
           "    float2 f2 = f * f; float2 f3 = f2 * f;\n"
           "    float4 cw = float4(-f3.x + 3 * f2.x - 3 * f.x + 1,\n"
           "                        3 * f3.x - 6 * f2.x + 4,\n"
           "                       -3 * f3.x + 3 * f2.x + 3 * f.x + 1,\n"
           "                        f3.x) / 6.0;\n"
           "    float4 ch = float4(-f3.y + 3 * f2.y - 3 * f.y + 1,\n"
           "                        3 * f3.y - 6 * f2.y + 4,\n"
           "                       -3 * f3.y + 3 * f2.y + 3 * f.y + 1,\n"
           "                        f3.y) / 6.0;\n"
           "    float4 acc = 0;\n"
           "    [unroll] for (int yy = 0; yy < 4; yy++) {\n"
           "        float4 row = 0;\n"
           "        [unroll] for (int xx = 0; xx < 4; xx++)\n"
           "            row += cw[xx] * tex.SampleLevel(samp,\n"
           "                (fl + float2(xx, yy) + 0.5) / (float2)d, 0);\n"
           "        acc += ch[yy] * row;\n"
           "    }\n"
           "    return acc; }";
}

static void destroySkyLoRT() {
    SAFE_RELEASE(s_skyLoRtv);
    SAFE_RELEASE(s_skyLoTex);
    SAFE_RELEASE(s_skyLoSrv);
    s_skyLoW = s_skyLoH = 0;
}

// (#2316 M档回退二分) 临时诊断开关 (定案后移除):
// FCC_SKYLO=0 — 禁用中低档半分合成 RT (走原全分辨率路径)
static bool skyLoEnabled() {
    static int v = -1;
    if (v < 0) {
        v = 1;
        if (const char* e = fcc::envGet("FCC_SKYLO")) if (*e) v = atoi(e) ? 1 : 0;
    }
    return v != 0;
}

// 主线程 (frame 内懒建/档切换重建): 中低档建半分 RT, High 销毁
// (#13708-1 回滚风主令: 半分=星空严重模糊不可接受 — High+ 恒全分辨率;
// 500fps 改走 ps_sky 成本定向优化路径)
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

// (#2873) 云重光照常量打包 pass: 复用 s_psClouds (lightPack=1, 2×2 viewport) —
// 与 dome march 同一份光照公式 (cloudLightTerms), 零双份实现漂移。
// 返回 false = 小图不可用 → 合成端必须停云合成 (否则散射基 ×0 = 黑云)。
static bool dispatchCloudLightPack(const CBSky& cb) {
    if (!ensureCloudLightPack() || !s_psClouds || !s_cbClouds) return false;
    const float sig[15] = { cb.sunDir[0], cb.sunDir[1], cb.sunDir[2], cb.moonI,
                            cb.sunColor[0], cb.sunColor[1], cb.sunColor[2],
                            cb.moonColor[0], cb.moonColor[1], cb.moonColor[2],
                            cb.turbidity,
                            // (#2873①a) cloudGloom/duskGnd 的层几何输入 — 与 dome
                            // march 同源的 show 冻结快照 (旧 cbL 未填这些 → 打包端
                            // cloudBase/farKm/coverage/density/thick 全为 0)
                            s_showSnap.altitude, s_showSnap.thickness,
                            s_showSnap.coverage, s_showSnap.density };
    if (s_lightPackValid && memcmp(sig, s_lightPackSig, sizeof(sig)) == 0)
        return true;   // 光照输入未变 → 复用上次打包值 (静止场景零 dispatch)
    memcpy(s_lightPackSig, sig, sizeof(sig));
    CBClouds cbL = {};
    memcpy(cbL.sunDir, cb.sunDir, sizeof(cbL.sunDir));
    memcpy(cbL.moonDir, cb.moonDir, sizeof(cbL.moonDir));
    cbL.moonI = cb.moonI;
    memcpy(cbL.sunColor, cb.sunColor, sizeof(cbL.sunColor));
    cbL.turbidity = cb.turbidity;
    memcpy(cbL.moonColor, cb.moonColor, sizeof(cbL.moonColor));
    cbL.dayF = cb.dayF;
    cbL.cloudBase = s_showSnap.altitude;
    cbL.cloudThick = s_showSnap.thickness;
    cbL.coverage = s_showSnap.coverage;
    cbL.density = s_showSnap.density;
    cbL.farKm = 40.0f;   // = sky_common skCloudFarKm (march 同值)
    cbL.lightPack = 1.0f;
    drawQuadSub(s_cloudLight.rtv, 0, 0, 2, 2, s_psClouds, nullptr, 0,
                s_cbClouds, &cbL, sizeof(cbL));
    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    s_lightPackValid = true;
    return true;
}

// (#3082 W) 天气场纹理: 创建 + 按 CB 签名烘焙 (签名=即将使用该 CB 的块输入)
static bool ensureWeatherRT() {
    if (s_weatherTex) return true;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = kWeatherRes;
    td.Height = kWeatherRes;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32_FLOAT;   // 全精度 (烘焙值=解析式逐位, 仅插值滤波差)
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_weatherTex))) return false;
    g_dx11.device->CreateRenderTargetView(s_weatherTex, nullptr, &s_weatherRtv);
    g_dx11.device->CreateShaderResourceView(s_weatherTex, nullptr, &s_weatherSrv);
    if (!s_weatherRtv || !s_weatherSrv) {
        SAFE_RELEASE(s_weatherSrv);
        SAFE_RELEASE(s_weatherRtv);
        SAFE_RELEASE(s_weatherTex);
        return false;
    }
    return true;
}

static void bakeWeatherIfNeeded(const CBClouds& cb) {
    if (!g_dx11.device || !g_dx11.context || !s_psClouds) return;
    const float sig[7] = { cb.time, cb.morphLive, cb.windX, cb.windZ,
                           cb.coverage, cb.cloudBase, cb.cloudThick };
    if (s_weatherValid && memcmp(sig, s_weatherSig, sizeof(sig)) == 0) return;
    if (!ensureWeatherRT()) return;
    // 烘焙写 t11 纹理前解绑 (上一帧块 draw 可能仍绑其 SRV = feedback)
    ID3D11ShaderResourceView* nullSrv = nullptr;
    g_dx11.context->PSSetShaderResources(11, 1, &nullSrv);
    CBClouds cbW = cb;
    cbW.lightPack = 0.0f;
    cbW.weatherPack = 1.0f;
    cbW.weatherQ = cb.farKm * 1000.0f / 6000.0f;   // = sky_common 层远界折算 (消费端同式)
    cbW.domeSize = (float)kWeatherRes;             // bake pass 复用 r11.z 作目标尺寸
    drawQuadSub(s_weatherRtv, 0, 0, kWeatherRes, kWeatherRes, s_psClouds,
                nullptr, 0, s_cbClouds, &cbW, sizeof(cbW));
    ID3D11RenderTargetView* nullRtv = nullptr;     // RTV→SRV 同帧解绑 (块 draw 要绑 t11)
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    memcpy(s_weatherSig, sig, sizeof(sig));
    s_weatherValid = true;
}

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
    // #2793: 15→17 槽 (t14/15/16=星座连线动态段表/tile CSR/引用表)
    // (#2873) 17→20 槽: #2795 t17(天空辐射LUT) / #2804 t18(trail活场) 自加入
    // 起从未扩槽 → ps_sky 传 19 个但只绑到 t16, t17/t18 实为未绑定 (LUT 恒
    // A=0 回退解析链 ≈300 ALU/px, trailLive override 失效)。扩到 t19
    // (#2873 云重光照常量小图) 时一并根修。
    // (#3139十轮) 20→21 槽: t20 = 低频 hEff 场。
    ID3D11ShaderResourceView* srv[21] = {};
    for (int i = 0; i < nSrv && i < 21; i++) srv[i] = srvs[i];
    g_dx11.context->PSSetShaderResources(0, 21, srv);
    g_dx11.context->Draw(4, 0);
    ID3D11ShaderResourceView* nullSrv[21] = {};
    g_dx11.context->PSSetShaderResources(0, 21, nullSrv);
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
    // (#3072③) env A/B: march 步进覆盖 (向光步同比折算, 保持档位比例)
    registerSkyAbEnv();
    if (s_abSteps > 0.f && steps > 0.f) {
        lightSteps = (std::max)(1.0f, lightSteps * s_abSteps / steps);
        steps = s_abSteps;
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
static DomeRT s_trail[2] = {{nullptr, nullptr, nullptr, nullptr}};
static DomeRT s_trailGen[2] = {{nullptr, nullptr, nullptr, nullptr}};
static DomeRT s_trailRad[2] = {{nullptr, nullptr, nullptr, nullptr}};
static int s_trailGenCur = 0;
static ID3D11PixelShader* s_psTrailGen = nullptr;  // 生成场 pass (78aed96 式)
static ID3D11PixelShader* s_psTrailRad = nullptr;  // 半径记录场 pass (78aed96 式)
static ID3D11Buffer* s_cbTrailGen = nullptr;
static float s_trailGenAabbMin[2] = {1e30f, 1e30f};
static float s_trailGenAabbMax[2] = {-1e30f, -1e30f};
// (#2873⑦ 风主令#14592) 生成笔刷角半径 tanδ 锁存 → CB r14.z: march 端把笔迹读作
// 「视线×层中面交点为球心、世界半径 = 交点斜距·tanδ」的有限体积圆棍 (沿视线弦长
// ≈2rW), 而不是贯穿整层的无限柱 (旧掠射视路穿 30+km → τ 饱和 = 密实白条、滑条无效)。
// 只在生成 stamp 更新 → Shift/驱散不改已生成材质 (#2730)。
static float s_trailTanD = 0.0f;
// (#2865) #2663二轮 周期冻结快照 s_trailSnap 退役 — march/云影/override 一律
// 直读活场并按各自纹理 advection 基准做风补偿 (同源单一公式), 冻结副本既无
// 补偿又使 prev 缺 trail (crossfade 期笔迹淡出) = 块状闪烁与硬边界来源
static int s_trailCur = 0;
static ID3D11PixelShader* s_psTrail = nullptr;   // 热重载链
static ID3D11Buffer* s_cbTrail = nullptr;
static double s_trailLastActiveT = -1e9;   // 最近有效滑条时刻 (排空窗基准)
static double s_trailLastT = -1.0;         // 上次更新 pass 时刻 (decay dt)
static bool s_trailOn = false;             // march 端生效标志 (含排空窗)
// #2795 最近一次实际 stamp 沉积时刻 — 快照周期收紧(trailFast)只应覆盖
// 真正的描绘期; 滑条非零但从未划线时保持常规周期 (0.09s 紧周期+8块/帧
// 全速 march = 空场场景的帧率杀手)
static double s_trailLastStampT = -1e9;
// #13708-1 无云空闲判据用: 场内容能量镜像 (stamp 注入 + τ 衰减, CPU 计数
// 免 GPU 回读) — 能量>ε = 场有可见内容; τ=8s 场衰减同源, 3τ 后残值≈5%
static float s_trailEnergy = 0.0f;
// (#13762) trail 场坐标 AABB (brush 域剔除): stamp 时扩展, 排空重置。场坐标 =
// 视线与参考面 refH 交点 xz (#2851) → march 端按同一投影坐标测试, AABB ⊇ 场非零
// 域是等价性前提 — 外扩 6·max(椭圆半轴)+512m 覆盖风平流/核地板全部扩域; 域外剔除纯赚。
static float s_trailAabbMin[2] = {1e30f, 1e30f};
static float s_trailAabbMax[2] = {-1e30f, -1e30f};
static inline void trailAabbReset() {
    s_trailAabbMin[0] = s_trailAabbMin[1] = 1e30f;
    s_trailAabbMax[0] = s_trailAabbMax[1] = -1e30f;
}
static inline void trailAabbExtend(float x, float z, float r) {
    const float m = 6.0f * r + 512.0f;
    s_trailAabbMin[0] = (std::min)(s_trailAabbMin[0], x - m);
    s_trailAabbMax[0] = (std::max)(s_trailAabbMax[0], x + m);
    s_trailAabbMin[1] = (std::min)(s_trailAabbMin[1], z - m);
    s_trailAabbMax[1] = (std::max)(s_trailAabbMax[1], z + m);
}
// 鼠标轨迹段状态 (图片 UV 域; 段稠密化沿轨迹插值 stamp)
static bool s_mTrailValid = false;
static float s_mTrailU = 0.0f, s_mTrailV = 0.0f;
static double s_mTrailLastT = -1.0;

// #2730 E2E 笔迹注入 (debug-server sky RPC, 不动真实键鼠): kind=1 直接给图片
// UV 笔迹点, kind=0 给 DX px 覆盖鼠标采样; frames 帧内走同一 updateCloudTrail 链
static SRWLOCK s_ovLock = SRWLOCK_INIT;
struct TrailOv { float x, y, u, v; int frames, kind; };
static TrailOv s_ov = {};
static int s_lastStampN = 0;   // 上一帧沉积 stamp 数 (验收取证)
static float s_lastDissK = -1.0f;   // #2765 最近上传 CB 的消散系数 k (取证)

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
static constexpr float kTrailTexM = 81920.0f / 2048.0f;  // 世界米/texel (40m)
// #2730: 笔迹交点可视距封顶 (farKm=40 → 0.95=38km, 纹理域±40.96km 内) —
// 射线与云层相交点超过本距即不可渲染 (与普通云 far 裁剪同语义)。
static constexpr float kTrailFarEdgeM = 38000.0f;   // 与普通云 far 裁剪同语义
// #13368 (风主令): 笔迹屏幕直径 = |滑条| × 图片宽度px × 本系数 — 沉积半径随交点
// 距离等比放大 (与 cloudXZToScreen srPx 互逆) → 全天空等粗, 不随仰角撑成桶状/缩成发丝。
static constexpr float kTrailDiaFrac = 0.3f;   // 笔刷屏幕直径系数 (风主#13368)
// #2851 交互参考面高度与族别发育量 — 与 sky_common.hlsl skTrailRefH/skTrailDev
// **同式** (CPU stamp/脏区投影与 shader march 采样必须逐位一致)。refH 恒 >0 →
// cloudAltitude=0 时不再退化到相机原点 (旧 #2848 NaN 根因结构性消除)。
// #2851 交互参考面高度 = **常量** (与 sky_common skTrailRefH 同值): 只是方向→场
// 坐标的参数化标度, 常量才能与 dome 快照冻结参数解耦 (按 alt/thk 推导会在滑条编辑
// 后出现 live 直写用旧快照 refH ≠ CPU stamp refH → 带体整片不显示)。
static inline float trailRefH() { return 2000.0f; }
// #2851 地平线压缩系数 (与 sky_common skTrailRefK 同值): 场映射 c = refH·dir.xz/
// (dir.y + κ) → 地平线落在有限半径 refH/κ=13.3km (纯平面交点 refH·cotθ 在 θ<2.8°
// 超出场域 ±40.96km → 近地平线 stamp 被拒, 划不出云)。
static inline float trailRefK() { return 0.15f; }
// 方向 → 场坐标 (与 skTrailRayC 同式; dir.y+κ>0 恒成立)
static inline void trailDirToXZ(float yaw, float pitch, float& ox, float& oz) {
    float f = trailRefH() / (sinf(pitch) + trailRefK());
    float cp = cosf(pitch);
    ox = sinf(yaw) * cp * f;
    oz = cosf(yaw) * cp * f;
}
// 场坐标半径 → 仰角 (imageUVToCloudXZ 的反解): |c|=refH·cosθ/(sinθ+κ) 的二次根
// s = (√(R²(1−κ²)+1) − R²κ)/(R²+1), R=|c|/refH (取 θ∈[0,π/2] 分支)
static inline float trailXZToPitch(float horiz) {
    float R = horiz / trailRefH();
    float k = trailRefK();
    float s = (sqrtf(R * R * (1.0f - k * k) + 1.0f) - R * R * k) / (R * R + 1.0f);
    return asinf((std::min)(s, 1.0f));
}
static inline float trailRodDevAlt(float alt, float thick) {
    float dev = (std::min)(std::max((thick - 400.0f) / 2600.0f, 0.0f), 1.0f);
    float t = (std::min)(std::max((alt - 2200.0f) / 1800.0f, 0.0f), 1.0f);
    return dev * (1.0f - 0.75f * t * t * (3.0f - 2.0f * t));
}
static inline float trailRodDev(const weather::Params& p) {
    return trailRodDevAlt(p.cloudAltitude, p.cloudThickness);
}
// #2851 族别竖向发育顶比例 famTop — 与 sky_common.hlsl skTrailRod **同式**:
// 立柱高度 = famTop·cloudThickness (薄层至少 ~300m, 否则光学厚度趋零看不见)
static inline float trailRodTopFracAlt(float alt, float thick) {
    float dev = trailRodDevAlt(alt, thick);
    return (std::max)(0.16f + 0.84f * dev,
                      (std::min)(1.0f, 300.0f / (std::max)(thick, 1.0f)));
}
static inline float trailRodTopFrac(const weather::Params& p) {
    return trailRodTopFracAlt(p.cloudAltitude, p.cloudThickness);
}
// #2851 云底高度地板 (与 skTrailGenC 同值): alt→0 时柱位无定义 (层底=相机处)
static constexpr float kTrailBaseFloorM = 200.0f;
// (#2865) 「dome 烘焙为空」镜像阈: 以 **烘进 show 的 coverage** (s_showSnap)
// 判定, 不用用户实时滑条 — 合成裁剪/门控必须建立在 dome 实际内容上
// (旧 cov<=0.003 实时判定在拖覆盖率时把仍含云的 show 一刀切掉 = 云整体消失)。
static constexpr float kCloudBakedEmptyCov = 0.003f;
// #2851 立柱顶端仰角: 竖直柱自云底 (视线仰角 theta) 起立 rodH 高, 其顶在屏幕上
// 的仰角 = atan(tanθ·(1+rodH/baseAlt)) — live 直写区/合成 override 门控必须覆盖
// 「鼠标点 → 柱顶」整段竖向跨度 (旧只覆盖角半径δ圆盘 → 棍上部延迟显现)
static inline float trailRodTopTheta(float theta, float baseAlt, float rodH) {
    return atanf(tanf(theta) * (1.0f + rodH / (std::max)(baseAlt, kTrailBaseFloorM)));
}
// #2851 本帧 stamp 的屏幕足迹包络 (图片UV) — 与场 AABB 投影取并集填 cb.trailBox
static float s_trailSbMin[2] = {2.0f, 2.0f};
static float s_trailSbMax[2] = {-1.0f, -1.0f};
static inline void trailScreenReset() {
    s_trailSbMin[0] = s_trailSbMin[1] = 2.0f;
    s_trailSbMax[0] = s_trailSbMax[1] = -1.0f;
}
static inline void trailScreenExtend(float u0, float u1, float v0, float v1) {
    if (u1 < u0) (std::swap)(u0, u1);
    if (v1 < v0) (std::swap)(v0, v1);
    s_trailSbMin[0] = (std::min)(s_trailSbMin[0], u0);
    s_trailSbMax[0] = (std::max)(s_trailSbMax[0], u1);
    s_trailSbMin[1] = (std::min)(s_trailSbMin[1], v0);
    s_trailSbMax[1] = (std::max)(s_trailSbMax[1], v1);
}
// 场足迹方位向半轴地板 (1.5 texel = 60m): 亚纹el级细笔刷按此铺开 → 连续不断珠
static constexpr float kTrailAxisMinM = 60.0f;
static float s_trailGrowL = 0.0f;    // 带半径目标 (场方位向米)
static float s_trailGrowPx = 0.0f;   // 同一目标的屏幕 px 半径 (overlay 黄圈)
static unsigned s_trailUpdId = 0;    // (保留: 诊断/未来用途)

struct CBTrailT {                     // 与 ps_cloud_trail.hlsl 严格一致
    float r0[4];                      // x=dissK(生成带消散速度系数=cloudEvolve/0.1, #2765:
                                       // 0=永不消散/1=当前速度), y=decayG(驱散τ),
                                       // z=spread(本帧膨胀 texel), w=ampCap(幅上限)
    float r1[4];                      // x=stamp数, yz=pad, w=pad
    float r2[4];                      // xy=风平流uv偏移(本帧), z=湍流时间(s,wrap512),
                                       // w=帧dt (十一轮消散湍流)
    float splats[32][4];              // 种子线: xy=场坐标(#2851=视线与参考面交点 xz),
                                       // z=方位向半轴_m, w=strength带符号 (+生成/−驱散)
    float splatsAx[32][4];            // #2851 等角圆盘的径向界: xy=径向单位向量(自
                                       // 相机向外), z=θ−δ 外向半轴_m, w=θ+δ 内向
                                       // 半轴_m (投影非线性 → 不对称)
};
// (#2870) 生成链 CB (78aed96 布局): r1.x=生成场stamp数 / r1.y=半径场stamp数;
// 生成场与半径场 pass 共用本 CB (同 78aed96 双 pass 单 CB); 风平流=0.6·wind
// 世界XZ 域 (78aed96 值, 与 kCloudAdvectK 同源)。
struct CBTrailGenT {
    float r0[4];                      // x=dissK, y=decayG(空转), z=pad, w=ampCap
    float r1[4];                      // x=生成stamp数, y=半径stamp数, zw=pad
    float r2[4];                      // xy=风平流uv偏移(世界XZ), z=湍流时间, w=帧dt
    float splatsGen[32][4];           // 生成: xy=层中交点XZ, z=lM半径_m, w=+1
    float splatsRad[32][4];           // 半径场: xy=层中交点XZ, z=lM半径_m, w=+1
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
    // (#2870) 生成链: 生成场 + 半径记录场 (78aed96 语义, 与驱散场同格式)
    const float zeroG[4] = {0, 0, 0, 0};
    for (int i = 0; i < 2; i++) {
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_trailGen[i].tex)) ||
            FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_trailRad[i].tex)))
            return false;
        g_dx11.device->CreateRenderTargetView(s_trailGen[i].tex, nullptr, &s_trailGen[i].rtv);
        g_dx11.device->CreateShaderResourceView(s_trailGen[i].tex, nullptr, &s_trailGen[i].srv);
        g_dx11.device->CreateRenderTargetView(s_trailRad[i].tex, nullptr, &s_trailRad[i].rtv);
        g_dx11.device->CreateShaderResourceView(s_trailRad[i].tex, nullptr, &s_trailRad[i].srv);
        if (!s_trailGen[i].rtv || !s_trailGen[i].srv ||
            !s_trailRad[i].rtv || !s_trailRad[i].srv) return false;
        g_dx11.context->OMSetRenderTargets(1, &s_trailGen[i].rtv, nullptr);
        g_dx11.context->ClearRenderTargetView(s_trailGen[i].rtv, zeroG);
        g_dx11.context->OMSetRenderTargets(1, &s_trailRad[i].rtv, nullptr);
        g_dx11.context->ClearRenderTargetView(s_trailRad[i].rtv, zeroG);
    }
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
    // 轨迹更新 CB
    D3D11_BUFFER_DESC cd = {};
    cd.Usage = D3D11_USAGE_DYNAMIC;
    cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    cd.ByteWidth = sizeof(CBTrailT);
    g_dx11.device->CreateBuffer(&cd, nullptr, &s_cbTrail);
    if (!s_cbTrail) return false;
    cd.ByteWidth = sizeof(CBTrailGenT);
    g_dx11.device->CreateBuffer(&cd, nullptr, &s_cbTrailGen);
    if (!s_cbTrailGen) return false;
    return true;
}
static void destroyTrailRT() {
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(s_trail[i].srv);
        SAFE_RELEASE(s_trail[i].rtv);
        SAFE_RELEASE(s_trail[i].tex);
        SAFE_RELEASE(s_trailGen[i].srv);   // (#2870) 生成链资源
        SAFE_RELEASE(s_trailGen[i].rtv);
        SAFE_RELEASE(s_trailGen[i].tex);
        SAFE_RELEASE(s_trailRad[i].srv);
        SAFE_RELEASE(s_trailRad[i].rtv);
        SAFE_RELEASE(s_trailRad[i].tex);
    }
    s_trailCur = 0;
    s_trailGenCur = 0;
    SAFE_RELEASE(s_cbTrail);
    SAFE_RELEASE(s_cbTrailGen);
    s_trailCur = 0;
    s_trailOn = false;
    s_trailLastT = -1.0;
    s_mTrailValid = false;
}

// 图片 UV → 笔迹**场坐标** (#2851: 方向域映射 c = refH·dir.xz/(dir.y+κ), 与
// sky_common skTrailRayC 同式)。云层内任意采样点 p=rd·t 的 p.xz/(p.y+κ|p|) **只由
// 视线方向决定** → 同一条视线映射到同一场坐标, 于是: 生成充满整条穿层段 (自云底
// 起立的棍, 位置恒=鼠标射线与云底面交点)、驱散贯穿「相机↔鼠标点云底部3D位置」整条
// 直线、笔刷屏幕等粗 (风主#14283/#2851)。返回 false = 地平线以下 / 射线到不了可视
// 云层 (层底首交超出 farEdge)。
static bool imageUVToCloudXZ(float iu, float iv, const weather::Params& p,
                             const weather::State& st, const ImageXform& xf,
                             float& ox, float& oz, float& tRefOut) {
    float fv = p.fovVRad();
    float asp = xf.dw / (std::max)(xf.dh, 1e-4f);
    float fovH = 2.0f * atanf(tanf(fv * 0.5f) * (std::max)(asp, 1e-4f));
    float yaw = (iu - 0.5f) * fovH;
    float pitch = (st.horizonV - iv) * fv;
    if (pitch <= 0.005f) return false;   // 地平线及以下
    float sp = (std::max)(sinf(pitch), 1e-4f);
    if (p.cloudAltitude / sp > kTrailFarEdgeM) return false;  // 层底首交超出可视距
    trailDirToXZ(yaw, pitch, ox, oz);
    tRefOut = sqrtf(ox * ox + oz * oz) / (std::max)(cosf(pitch), 1e-4f);
    return true;
}

// (#2870 风主令#14435: 生成云恢复 78aed96 链) 生成链专用平面交点函数
// (78aed96 原式): 层底平面交点 ox/oz (驱散带体 stamp 不用本函数) + **层中
// 交点 mx/mz** (生成 stamp 基准 — GPU skTrailTubeRho 管轴同式 0.5·(t0+min(t1,
// far)))。生成场=平面交点世界 XZ 域 (march 逐采样点采 p.xz → 真实 3D 管消费)。
static bool imageUVToCloudXZPlane(float iu, float iv,
                                  const weather::Params& p,
                                  const weather::State& st,
                                  const ImageXform& xf,
                                  float& ox, float& oz, float& t3Out,
                                  float* mxOut = nullptr, float* mzOut = nullptr,
                                  float* mtOut = nullptr) {
    float fv = p.fovVRad();
    float asp = xf.dw / (std::max)(xf.dh, 1e-4f);
    float fovH = 2.0f * atanf(tanf(fv * 0.5f) * (std::max)(asp, 1e-4f));
    float yaw = (iu - 0.5f) * fovH;
    float pitch = (st.horizonV - iv) * fv;
    if (pitch <= 0.005f) return false;   // 地平线及以下
    float cb = p.cloudAltitude;
    float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch);
    float t0 = cb / std::max(sp, 1e-4f);
    if (t0 > kTrailFarEdgeM) return false;   // 连层底都到不了: 该方向本无云可画
    ox = sy * cp * t0;
    oz = cy * cp * t0;
    t3Out = t0;
    if (mxOut || mzOut || mtOut) {
        float t1 = (cb + p.cloudThickness) / std::max(sp, 1e-4f);
        float tMid = 0.5f * (t0 + (std::min)(t1, kTrailFarEdgeM));
        if (mxOut) *mxOut = sy * cp * tMid;
        if (mzOut) *mzOut = cy * cp * tMid;
        if (mtOut) *mtOut = tMid;
    }
    if (fabsf(ox) > 40960.0f || fabsf(oz) > 40960.0f) return false;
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

// 笔迹场坐标 → 屏幕 px (#2851: imageUVToCloudXZ 的反解 — κ压缩方向域映射反解
// pitch=trailXZToPitch(|c|), yaw=atan2(x,z))
static bool cloudXZToScreen(float x, float z, float radiusM,
                            const weather::Params& p,
                            const weather::State& st,
                            const ImageXform& xf,
                            float& sx, float& sy, float& srPx) {
    float horiz = sqrtf(x * x + z * z);
    if (horiz < 1.0f) return false;
    float pitch = trailXZToPitch(horiz);
    if (pitch <= 0.005f) return false;
    float sp = (std::max)(sinf(pitch), 1e-4f);
    if (p.cloudAltitude / sp > kTrailFarEdgeM) return false;   // 该方向本无可视云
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
    srPx = radiusM / horiz * (xf.dw / (std::max)(fovH, 1e-4f));  // 方位向米→px
    return true;
}

// #2804 场坐标→图片UV (cloudXZToScreen 前段同式, 止于 uv 无屏幕px/半径换算)
// — 纯 trail 合成裁剪盒的 8 点投影采样用
static bool cloudXZToUV(float x, float z, const weather::Params& p,
                        const weather::State& st, const ImageXform& xf,
                        float& u, float& v) {
    float horiz = sqrtf(x * x + z * z);
    if (horiz < 1.0f) return false;
    float pitch = trailXZToPitch(horiz);
    if (pitch <= 0.005f) return false;
    float sp = (std::max)(sinf(pitch), 1e-4f);
    if (p.cloudAltitude / sp > kTrailFarEdgeM) return false;
    float yaw = atan2f(x, z);
    float fv = p.fovVRad();
    float asp = xf.dw / (std::max)(xf.dh, 1e-4f);
    float fovH = 2.0f * atanf(tanf(fv * 0.5f) * (std::max)(asp, 1e-4f));
    u = 0.5f + yaw / fovH;
    v = st.horizonV - pitch / fv;
    return true;
}

// ── (#2804/#13987) 脏区 live 直写辅助: 世界点→dome oct uv 投影 ──
// skOctEncode 同式 (45°Y 预旋 + L1 归一); 纯方向球面量
static void stampUvProject(float wx, float wz, float hAlt,
                           float& u, float& v) {
    float len = sqrtf(wx * wx + hAlt * hAlt + wz * wz);
    if (len < 1.0f) len = 1.0f;
    float dx = wx / len, dy = hAlt / len, dz = wz / len;
    const float kR = 0.70710678f;
    float rx = dx * kR - dz * kR, rz = dx * kR + dz * kR;
    float s1 = fabsf(rx) + fabsf(dy) + fabsf(rz);
    float X = rx / s1, Z = rz / s1;
    u = (X + Z + 1.0f) * 0.5f;
    v = (Z + 1.0f - X) * 0.5f;
}
// stamp 足迹 (平板交点 wx,wz @hAlt, 带半径 rM) → 命中的 dome 块位图。
// 角半径→uv 膨胀: oct 赤道 1uv=π/2 rad → 1 rad=2/π uv, ×2 曲率/风漂余量。
// (#2865) 旧并入 oct uv 纪元矩形 (任意像素窗口直写) 改块位图: 即时重 march
// 与周期块同粒度同公式 → 窗口边界台阶归零, 成本∝命中块数 (上限见 frame())
static void stampUvExtendCur(float wx, float wz, float hAlt, float rM) {
    float len = sqrtf(wx * wx + hAlt * hAlt + wz * wz);
    // #2848: 足迹球包含相机 (仅 cloudAltitude≈0 时层底基准落到脚下 t0=0) → 方向无
    // 定义; 旧式继续投影得 s1=0 → X=0/0=NaN 污染矩形 → 直写退化为整 dome 每帧
    // 全量 march (200→20fps 根因)。带体在层中基准另行投影, 此处跳过。
    if (len <= rM) return;
    float u, v;
    stampUvProject(wx, wz, hAlt, u, v);
    if (!std::isfinite(u) || !std::isfinite(v)) return;
    float angR = atanf((std::max)(rM, 8.0f) / (std::max)(len, 1.0f));
    const float pad = angR * 1.2732f + 0.004f;
    int bu0 = (std::max)(0, (std::min)(7, (int)std::floorf((u - pad) * 8.0f)));
    int bu1 = (std::max)(0, (std::min)(7, (int)std::floorf((u + pad) * 8.0f)));
    int bv0 = (std::max)(0, (std::min)(7, (int)std::floorf((v - pad) * 8.0f)));
    int bv1 = (std::max)(0, (std::min)(7, (int)std::floorf((v + pad) * 8.0f)));
    for (int by = bv0; by <= bv1; by++)
        for (int bx = bu0; bx <= bu1; bx++)
            s_domeDirtyMask |= 1ull << (by * 8 + bx);
}

// (#2872) 笔迹足迹入环 (stamp/3D注入两端同一结构; 环满覆盖最旧槽)
static void trailFootAdd(float dx, float dz, float gx, float gz, float gy,
                         float dAng, float rG, float yA, float yB, double tDep) {
    int i = s_trailFootN % 256;
    s_trailFoot[i].dx = dx; s_trailFoot[i].dz = dz;
    s_trailFoot[i].gx = gx; s_trailFoot[i].gz = gz; s_trailFoot[i].gy = gy;
    s_trailFoot[i].dAng = dAng; s_trailFoot[i].rG = rG;
    s_trailFoot[i].yA = yA; s_trailFoot[i].yB = yB; s_trailFoot[i].tDep = tDep;
    s_trailFootN++;
}

// (#2872) 每帧重建脏块位图 — 环内未过期足迹按 march 采样**同源风补偿**投影。
// march 采样坐标 = 场坐标 + kCloudAdvectK·wind·(bakeNow−baseT), 而材质 tDep
// 时刻的场坐标 = P + K·wind·(bakeNow−tDep) → 该材质在 dome 中的显示位置恒为
// **baseT 帧坐标** P − K·wind·(tDep−baseT) (baseT=本纹理 advection 基准
// s_showT)。故足迹按此偏移投影 (=与 march 逐位同口径), 轮换/改风后自动校正。
// → 笔迹所在块每帧全部刷新 (材质幅/年龄同源), 无 stale 块、无直线块边界。
static void trailFootDirtBuild(double now, float windX, float windZ, bool stamps) {
    if (now < s_trailFootNextT) return;
    // 有新 stamp 逐帧重建; 静止期按 live 窗量级节流 (漂移量按 baseT 固定, 只
    // 幅/年龄缓变 → 节流不产生错位)
    s_trailFootNextT = now + (stamps ? 0.0 : 0.08);
    s_domeDirtyMask = 0;
    if (s_trailFootN <= 0 || s_domeShow < 0 || s_showT <= 0.0) return;
    const double liveWin = std::clamp(2.2 * s_cycleDur, 1.0, 4.0);
    const int nrec = (std::min)(s_trailFootN, 256);
    for (int i = 0; i < nrec; i++) {
        const TrailFoot& f = s_trailFoot[i];
        if (now - f.tDep > liveWin) continue;
        const float ageRef = (float)(f.tDep - s_showT);   // baseT 帧折算
        const float offX = windX * s_advectK * ageRef;
        const float offZ = windZ * s_advectK * ageRef;
        float cx = f.dx - offX, cz = f.dz - offZ;
        float horiz = sqrtf(cx * cx + cz * cz);
        if (f.dAng > 0.0f && horiz > 1.0f) {
            float th = trailXZToPitch(horiz);
            float sx = cx / horiz, sz = cz / horiz;
            for (int k = 0; k <= 2; k++) {
                float y = f.yA + (f.yB - f.yA) * (float)k * 0.5f;
                float hd = y / (std::max)(tanf(th), 1e-4f);
                float len = y / (std::max)(sinf(th), 1e-3f);
                stampUvExtendCur(sx * hd, sz * hd, y, f.dAng * len);
            }
        }
        if (f.rG > 0.0f) stampUvExtendCur(f.gx - offX, f.gz - offZ, f.gy, f.rG);
    }
    if (s_domeDirtyMask)
        s_domeDirtyUntilT = now + liveWin;   // 位图有效期 = live 窗 (材质烘焙进周期块后不再需要)
}

// 每帧 trail 场更新: 风平流+波前输运+双τ衰减 + 鼠标段 stamps (CPU)
// (#2663二轮 风主令#12560: 对齐喷气飞机航迹 — 生成=航迹云带 / 驱散=条带
// 空洞; 场随风漂移粘滞云介质, 十二轮起成形1s后停止扩散、纯消散)
static void updateCloudTrail(const ImageXform& xf, const weather::Params& p,
                             const weather::State& st, double now) {
    float brush = p.cloudMouseBrush;
    // #2663二十三轮 (风主令) → #2765 (风主令#13532): Shift 按下 = 云交互值
    // ×(-1.0) 仅反相 (生成↔驱散), 半径/幅度维持滑条原值 (旧 ×-2 的加倍撤销);
    // 松开恢复 — 只改生效值, 滑条/UI 显示不动; brush=0 时 Shift 仍为 0
    // (关闭语义不被修饰键翻转)
    if (inputcore::keyDown(VK_SHIFT)) brush *= -1.0f;  // (#3049) 统一核心Shift态
    // (#2873 风主令#14446⑤) 星空在显时云交互只允许**驱散**: 生成的云带会遮住
    // 星空不符现实。判据与 ps_sky starDayK 同源 (太阳仰角 <0.02rad≈1.1° 且
    // starIntensity>0 = 星空显示); 生成值置 0 = 笔刷不激活, 驱散 (brush<0) 保留。
    if (brush > 0.0f && p.starIntensity > 0.001f && st.sunDir[1] < -0.02f) brush = 0.0f;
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
    if (!s_trailOn) s_trailEnergy = 0.0f;   // 排空窗结束=场已归零 (防冻结)
    if (!s_trailOn) trailAabbReset();       // (#13762) 场归零同步重置 AABB
    if (!s_trailOn) {   // (#2870) 生成链 AABB 同步重置
        s_trailGenAabbMin[0] = s_trailGenAabbMin[1] = 1e30f;
        s_trailGenAabbMax[0] = s_trailGenAabbMax[1] = -1e30f;
        s_trailTanD = 0.0f;   // (#2873⑦) 场排空 → 角半径锁存同步归零
    }
    if (!s_trailOn || !s_psTrail || !ensureTrailRT()) return;
    double dt = (s_trailLastT > 0.0) ? now - s_trailLastT : 0.016;
    if (dt <= 0.0 || dt > 0.25) dt = 0.016;
    s_trailLastT = now;
    s_trailEnergy *= expf(-(float)dt / 8.0f);   // #13708-1 τ=8s 场衰减同源
    trailScreenReset();   // #2851 本帧 stamp 屏幕足迹包络重新累积 (cb.trailBox 并集)

    // ── 种子线 stamps (鼠标轨迹段稠密化; 沉积按划过距离计 → 速度/帧率无关) ──
    CBTrailT cbT = {};
    CBTrailGenT cbG = {};   // (#2870) 生成链 CB (78aed96 布局: 生成场+半径场)
    int nGen = 0;           // 生成链 stamp 数 (r1.x/r1.y)
    int nMouse = 0;        // stamp 数 (ps_cloud_trail.hlsl r1.x)
    float frameL = 0.0f;   // 本帧带半径目标 (世界 m)
    const float fv = p.fovVRad();
    const float dhPx = std::max(xf.dh, 1e-4f);
    const float fovH = 2.0f * atanf(tanf(fv * 0.5f) * (std::max)(xf.dw / dhPx, 1e-4f));
    // #2851 立柱几何 (与 sky_common skTrailGenC/skTrailRod 同式): 柱高 = famTop·
    // cloudThickness, 云底基准高度取地板值防 alt→0 (柱塌到相机处)
    const float baseAlt = (std::max)(p.cloudAltitude, kTrailBaseFloorM);
    const float rodH = trailRodTopFrac(p) * p.cloudThickness;
    // 幅上限 = |滑条| (滑条关而3D注入激活时不钳制); 沉积量 ∝ 上限 →
    // brush=0.01 几乎不见 / 1.0浓带 (风主令#12583②)
    const float ampCap = brushWant ? std::max(std::fabs(brush), 0.001f) : 1.0f;
    const float sgn = brush > 0.0f ? 1.0f : -1.0f;
    if (brushWant) {
        // #2730: E2E 注入优先 (kind=1 图片 UV 笔迹点 / kind=0 DX px), 否则真实鼠标
        bool haveMouse = false, ovUv = false;
        float oiu = 0.0f, oiv = 0.0f;
        float mx = 0.0f, my = 0.0f;
        AcquireSRWLockExclusive(&s_ovLock);
        if (s_ov.frames > 0) {
            if (s_ov.kind == 1) { oiu = s_ov.u; oiv = s_ov.v; ovUv = true; }
            else { mx = s_ov.x; my = s_ov.y; }
            s_ov.frames--;
            haveMouse = true;
        }
        ReleaseSRWLockExclusive(&s_ovLock);
        // #13708-1 后台窗口不画云: 真实鼠标是全局坐标, 路过后台实例图片区
        // = 误 stamp (场能量持续注入 → dome march 永不停 = 500fps 杀手);
        // 诊断 overlay 注入不受影响 (haveMouse 已 true)
        if (!haveMouse && !g_fccKeyboardFocusLost)
            haveMouse = mouseScreenToDxPx(mx, my);
        if (haveMouse) {
            float iu, iv;
            bool onImg = ovUv ? (oiu >= 0.0f && oiu <= 1.0f && oiv >= 0.0f && oiv <= 1.0f)
                              : screenToImageUVLocal(xf, mx, my, iu, iv);
            if (ovUv) { iu = oiu; iv = oiv; }
            // 地平线以上才作用 (射线须到达云层)
            float xz[2], t3;
            bool projOk = onImg && iv < st.horizonV &&
                          imageUVToCloudXZ(iu, iv, p, st, xf, xz[0], xz[1], t3);
            s_mTrailLastT = now;
            // #13368 (风主令): 屏幕直径 = |滑条| × 图片宽度px × kTrailDiaFrac;
            // (#2870 风主令#14442: 生成/驱散轨迹半径 ×0.3)
            const float rPx = std::max(ampCap * xf.dw * kTrailDiaFrac * 0.5f
                                       * 0.3f, 1.0f);
            const float spcPx = rPx * 0.2f;   // 屏幕间距 (5× 冗余重叠, 与距离无关)
            // #2851 单一 stamp 基准 = 视线的κ压缩方向域场坐标 (同一场坐标覆盖整条
            // 视线): 生成 = 自云底起立的棍 (风主#14283), 驱散 = 整条直线穿透
            auto addStamp = [&](float uu, float vv) {
                float x, z, tRef;
                if (nMouse >= 32 ||
                    !imageUVToCloudXZ(uu, vv, p, st, xf, x, z, tRef))
                    return;
                float horiz = sqrtf(x * x + z * z);
                const float dAng = rPx * fv / dhPx;              // 屏幕角半径 δ (rad)
                const float theta = trailXZToPitch(horiz);       // 视线仰角 (κ反解)
                const float yawA = atan2f(x, z);
                // #2851 域定稿 = **方向域** (march/云影/override 统一按 c=refH·p.xz/
                // (p.y+κ|p|) 采样, 沿整条视线恒定 → 与 march 步进无关; κ 压缩使近
                // 地平线视线也落入场域)。stamp = 等角圆盘在κ压缩场中的**数值投影像**
                // (θ±δ/yaw±δ 四点 → 径向不对称、方位向随半径自然缩放) → 屏幕恒等粗
                // (#13368); 生成再按柱高封顶 δ ≤ 0.5·rodH/斜距 → 任何笔刷/云厚组合都
                // 读作**棍**而非墙 (风主#14283「生成云必需是棍状结构」), 位置恒=鼠标点
                // 云底3D交点。
                const float bAlt = (std::max)(baseAlt, kTrailBaseFloorM);
                const float x0 = bAlt / (std::max)(tanf(theta), 1e-4f);  // 云底水平距
                const float slant = sqrtf(x0 * x0 + bAlt * bAlt);
                float dAngUse = dAng;
                if (sgn > 0.0f)
                    dAngUse = (std::min)(dAng, rodH * 0.5f / (std::max)(slant, 1.0f));
                // (#2873⑦) 角半径锁存在**方向域 stamp** 处: 近地平线视线的世界平面交点
                // 超出 ±40.96km 场域被拒 (旧只在该分支锁存 → tanδ=0 → 天空底部生成体
                // 半径退化为 8m = 「天空底部完全不生成」#14596/#14592)
                if (sgn > 0.0f)
                    s_trailTanD = (std::max)(s_trailTanD, tanf(dAng));
                float cxo, czo, cxi, czi, cy1, cz1, cy2, cz2;
                trailDirToXZ(yawA, (std::max)(theta - dAngUse, 0.002f), cxo, czo);
                trailDirToXZ(yawA, (std::min)(theta + dAngUse, 1.5608f), cxi, czi);
                trailDirToXZ(yawA + dAngUse, theta, cy1, cz1);
                trailDirToXZ(yawA - dAngUse, theta, cy2, cz2);
                float hOut = sqrtf(cxo * cxo + czo * czo);
                float hIn = sqrtf(cxi * cxi + czi * czi);
                float duOut = (std::max)(hOut - horiz, kTrailAxisMinM);   // 外向半轴
                float duIn = (std::max)(horiz - hIn, kTrailAxisMinM);     // 内向半轴
                float aAz = (std::max)(0.5f * sqrtf((cy1 - cy2) * (cy1 - cy2) +
                                                   (cz1 - cz2) * (cz1 - cz2)),
                                      kTrailAxisMinM);                    // 方位向半轴
                // (#13762) 域剔除 AABB: 足迹的轴对齐包络 (外向/方位向取大者外扩,
                // trailAabbExtend 内部再按 6r+512m 保守)
                trailAabbExtend(x, z, (std::max)(aAz, duOut));
                // #2851 屏幕足迹 = **整段竖向跨度** (生成: 云底→柱顶; 驱散: 云底→
                // 层顶且方向域沿整条视线生效, 旧按柱顶截断 → 上部空洞要等一个快照
                // 周期才显现 = #14288)。dome 脏块位图自 #2872 起由
                // trailFootDirtBuild 每帧按风漂补偿后的材质当前位置重建 —
                // stamp 当帧一次性直写会让漂入新块的材质无人刷新 (块边界没对齐)。
                float yA = bAlt;
                float yB = (sgn > 0.0f) ? bAlt + rodH : bAlt + p.cloudThickness;
                float thTop = atanf(yB / (std::max)(x0, 1.0f));
                float thLo = (std::max)(theta - dAngUse, 0.005f);
                float thHi = (std::min)(((sgn < 0.0f) ? 1.5608f : thTop) + dAngUse,
                                        1.5608f);
                float gmxA = 0.0f, gmzA = 0.0f, gMidY = 0.0f, glM = 0.0f;
                // 合成端 override 门控盒 (图片UV): u 向 = yaw ± δ_use/cosθ, v 向 = 跨度
                float duAng = dAngUse / ((std::max)(cosf(theta), 0.2f) * fovH);
                trailScreenExtend(uu - duAng, uu + duAng,
                                  st.horizonV - thHi / fv, st.horizonV - thLo / fv);
                // 主场: 生成=+1 / 驱散=−2 (单划饱和=完全穿透云层)
                cbT.splats[nMouse][0] = x;
                cbT.splats[nMouse][1] = z;
                cbT.splats[nMouse][2] = aAz;
                cbT.splats[nMouse][3] = sgn * (sgn > 0.0f ? 1.0f : 2.0f);
                cbT.splatsAx[nMouse][0] = x / (std::max)(horiz, 1.0f);   // 径向单位向量
                cbT.splatsAx[nMouse][1] = z / (std::max)(horiz, 1.0f);
                cbT.splatsAx[nMouse][2] = duOut;
                cbT.splatsAx[nMouse][3] = duIn;
                nMouse++;
                if (aAz > frameL) frameL = aAz;   // 带半径目标 (overlay 黄圈同值)
                // (#2870 风主令#14435: 生成链 stamp 78aed96 原式) — 层中交点
                // (平面几何) + 沉积半径 lM 写生成场/半径记录场; 驱散 (sgn<0)
                // 不写生成链 (9dc0 驱散场单独承担, 生成材质经 march 端 trHole
                // 消费链被驱散场 G 削减 — 9dc0 驱散语义「生成材质一律清零」)
                if (sgn > 0.0f && nGen < 32) {
                    float gx, gz, gt, mx, mz, mt;
                    if (imageUVToCloudXZPlane(uu, vv, p, st, xf, gx, gz, gt,
                                              &mx, &mz, &mt)) {
                        // (#2870 风主令#14440: 驱散轨迹半径=生成的2倍根因)
                        // scale 按**层中交点距离 mt** (管实际所在) 折算世界
                        // 半径 → 屏幕粗细= rPx·(mt/mt)=rPx 与驱散轨迹一致;
                        // 旧用层底 gt(=t0) → 生成屏幕粗细=rPx·t0/tMid ≈ 一半
                        const float scale = fv * mt / dhPx;   // 屏幕 px → 世界米
                        const float lM = (std::max)(rPx * scale, 8.0f);
                        // (#2873⑦) 锁存笔刷角半径 (生成 stamp 才更新) → CB r14.z
                        s_trailTanD = (std::max)(s_trailTanD, tanf(dAng));
                        gmxA = mx; gmzA = mz; glM = lM;   // (#2872) 足迹环记录
                        gMidY = mt * sinf(theta);         // 管轴高度 (层中交点 y)
                        cbG.splatsGen[nGen][0] = mx;
                        cbG.splatsGen[nGen][1] = mz;
                        cbG.splatsGen[nGen][2] = lM;
                        cbG.splatsGen[nGen][3] = 1.0f;
                        cbG.splatsRad[nGen][0] = mx;
                        cbG.splatsRad[nGen][1] = mz;
                        cbG.splatsRad[nGen][2] = lM;
                        cbG.splatsRad[nGen][3] = 1.0f;
                        nGen++;
                        const float mA = 6.0f * lM + 512.0f;   // 78aed96 域剔除余量
                        s_trailGenAabbMin[0] = (std::min)(s_trailGenAabbMin[0], mx - mA);
                        s_trailGenAabbMax[0] = (std::max)(s_trailGenAabbMax[0], mx + mA);
                        s_trailGenAabbMin[1] = (std::min)(s_trailGenAabbMin[1], mz - mA);
                        s_trailGenAabbMax[1] = (std::max)(s_trailGenAabbMax[1], mz + mA);
                    }
                }
                // (#2872) 足迹入环 — 脏块位图每帧按材质当前位置重建 (见
                // trailFootDirtBuild), 驱散链 dAng>0 / 生成链 rG>0 各自投影
                trailFootAdd(x, z, gmxA, gmzA, gMidY, dAngUse, glM, yA, yB, now);
            };
            if (!projOk) {
                s_mTrailValid = false;   // 离开图片/地平线下: 段断开
            } else if (!s_mTrailValid) {
                addStamp(iu, iv);        // 首点起手
                s_mTrailU = iu; s_mTrailV = iv;
                s_mTrailValid = true;
            } else {
                float du = iu - s_mTrailU, dv = iv - s_mTrailV;
                float segPx = sqrtf((du * xf.dw) * (du * xf.dw) +
                                    (dv * xf.dh) * (dv * xf.dh));
                if (segPx > 0.45f * xf.dw) {
                    addStamp(iu, iv);    // 跨屏瞬移: 单点满量
                    s_mTrailU = iu; s_mTrailV = iv;
                } else {
                    // 稠密化: 屏幕间距≈spcPx → 并集恒连续无缝 (等粗下密度与距离无关);
                    // 帧预算(32)不足时本帧只推进 n/want 段, 剩余留到下帧 = 快划不断珠
                    int want = (int)(segPx / spcPx + 0.5f);
                    if (want < 1) want = 1;
                    int n = want > 32 ? 32 : want;
                    float frac = (float)n / (float)want;
                    float advU = s_mTrailU + du * frac;
                    float advV = s_mTrailV + dv * frac;
                    for (int k = 1; k <= n; k++)
                        addStamp(s_mTrailU + (advU - s_mTrailU) * (float)k / (float)n,
                                 s_mTrailV + (advV - s_mTrailV) * (float)k / (float)n);
                    s_mTrailU = advU; s_mTrailV = advV;
                }
            }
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
    // #2762: 3D注入世界 XZ=物体真实位置 (层内飞行) → 主场/半径场同位置双写
    // (生成 R=半径 / 驱散 G=带体空洞, 与鼠标路径同消费链)。
    AcquireSRWLockExclusive(&s_trailInjLock);
    // #2851: 3D注入世界 XZ=物体真实位置 (层内飞行) → κ压缩方向域场坐标 (与该点视线
    // 一致), 半径按角半径数值投影展开为不对称椭圆 (θ±δ/yaw±δ 四点), 生成封顶
    // 0.5·柱高保棍状; 脏区沿跨度链式投影 (与鼠标笔迹同一消费链)。
    const float injBase = (std::max)(baseAlt, kTrailBaseFloorM);
    const float injMidAlt = (std::max)(p.cloudAltitude + p.cloudThickness * 0.5f, 1.0f);
    for (int k = 0; k < s_trailInjN && nMouse < 32; k++) {
        float ix = s_trailInj[k].x, iz = s_trailInj[k].z, ir = s_trailInj[k].r;
        float sgnI = s_trailInj[k].s;
        float rho = (std::max)(sqrtf(ix * ix + iz * iz), 1.0f);
        float theta = atanf(injMidAlt / rho);                  // 注入点仰角
        float tOrig = sqrtf(rho * rho + injMidAlt * injMidAlt);
        float dAng = (std::max)(ir, 8.0f) / tOrig;             // 注入角半径
        if (sgnI > 0.0f)
            dAng = (std::min)(dAng, rodH * 0.5f / (std::max)(tOrig, 1.0f));
        float yawA = atan2f(ix, iz);
        float cx, cz;
        trailDirToXZ(yawA, theta, cx, cz);
        float horiz = sqrtf(cx * cx + cz * cz);
        if (fabsf(cx) > 40960.0f || fabsf(cz) > 40960.0f) continue;   // 超出场域
        float cox, coz, cix, ciz, cy1, cz1, cy2, cz2;
        trailDirToXZ(yawA, (std::max)(theta - dAng, 0.002f), cox, coz);
        trailDirToXZ(yawA, (std::min)(theta + dAng, 1.5608f), cix, ciz);
        trailDirToXZ(yawA + dAng, theta, cy1, cz1);
        trailDirToXZ(yawA - dAng, theta, cy2, cz2);
        float duOut = (std::max)(sqrtf(cox * cox + coz * coz) - horiz, kTrailAxisMinM);
        float duIn = (std::max)(horiz - sqrtf(cix * cix + ciz * ciz), kTrailAxisMinM);
        float aAz = (std::max)(0.5f * sqrtf((cy1 - cy2) * (cy1 - cy2) +
                                           (cz1 - cz2) * (cz1 - cz2)),
                               kTrailAxisMinM);
        cbT.splats[nMouse][0] = cx;
        cbT.splats[nMouse][1] = cz;
        cbT.splats[nMouse][2] = aAz;
        cbT.splats[nMouse][3] = s_trailInj[k].s;
        cbT.splatsAx[nMouse][0] = cx / (std::max)(horiz, 1.0f);
        cbT.splatsAx[nMouse][1] = cz / (std::max)(horiz, 1.0f);
        cbT.splatsAx[nMouse][2] = duOut;
        cbT.splatsAx[nMouse][3] = duIn;
        nMouse++;
        trailAabbExtend(cx, cz, (std::max)(aAz, duOut));   // (#13762) 域剔除 AABB
        float yA = injBase;
        float yB = (sgnI > 0.0f) ? injBase + rodH : injBase + p.cloudThickness;
        float thTop = atanf(yB / rho);
        float thLo = (std::max)(theta - dAng, 0.005f);
        float thHi = (std::min)(((sgnI < 0.0f) ? 1.5608f : thTop) + dAng, 1.5608f);
        // (#2872) 脏块位图改每帧按材质当前位置重建 → 此处只入足迹环 (驱散链方向域)
        trailFootAdd(cx, cz, 0.0f, 0.0f, 0.0f, dAng, 0.0f, yA, yB, now);
        float duAng = dAng / ((std::max)(cosf(theta), 0.2f) * fovH);
        float iu = 0.5f + atan2f(cx, cz) / fovH;
        trailScreenExtend(iu - duAng, iu + duAng,
                          st.horizonV - thHi / fv, st.horizonV - thLo / fv);
        if (aAz > frameL) frameL = aAz;   // 调用方半径=带半径目标
    }
    s_trailInjN = 0;
    ReleaseSRWLockExclusive(&s_trailInjLock);
    s_lastStampN = nMouse;   // #2730 验收取证: 本帧实际沉积 stamp 数
    s_trailEnergy += (float)nMouse;   // #13708-1 场能量注入 (每 stamp 等权)
    if (nMouse > 0)
        s_trailLastStampT = now;      // #2795 描绘活跃时刻 (周期收紧窗基准)

    // 带半径目标缓存: 无 stamp 帧沿用上一值 (排空窗内同宽渐渐消退)
    float growL = frameL > 0.0f ? frameL : s_trailGrowL;
    if (frameL > 0.0f) {
        s_trailGrowL = frameL;
        float sx, sy, sr;
        if (nMouse > 0 && cloudXZToScreen(cbT.splats[0][0], cbT.splats[0][1],
                                          frameL, p, st, xf, sx, sy, sr))
            s_trailGrowPx = sr;   // 屏幕 px 半径随距离自然透视 (与云带同式)
    }

    // #2663六轮/八轮 轨迹显示捕获: 种子线轨迹 (青) + 带半径目标圆 (黄) —
    // 云带应从无限细线渐渐渐宽到黄圈处 (#12567/#12583 同屏验证语义)
    if (s_trailDisp && nMouse > 0) {
        for (int k = 0; k < nMouse; k++) {
            float sx, sy, sr;
            if (!cloudXZToScreen(cbT.splats[k][0], cbT.splats[k][1],
                                 growL > 0.0f ? growL : kTrailAxisMinM,
                                 p, st, xf, sx, sy, sr))
                continue;
            s_trailDispRing[s_trailDispN % 128] = {sx, sy, sr, now};
            s_trailDispN++;
        }
    }

    // (#2795) 场能量镜像≈0 且本帧无 stamp/3D注入 = 场内容已排空 — 两个
    // 2048² 更新 pass (场+半径场) 纯空转 (衰减无内容可衰), 跳过。划线瞬间
    // energy>0 / stamp 计数>0 即恢复。τ=8s 衰减尾程 energy<0.01 = 残值
    // ≈5% 以下 (与 cloudIdle 同判据), 视觉已不可见。
    if (s_trailEnergy <= 0.01f && nMouse == 0)
        return;

    // ── 更新 pass: src ping → dst pong (风平流+包络/愈合+湍流纹理+stamps) ──
    // 十六轮: R 无 exp 衰减 (shader 年龄包络 0-22s 平台→30s 归零), r0[0] 弃用
    // #2765 (风主令#13529): 生成云带消散速度与云演化线性相关 — r0[0] 复用为
    // 系数 k=cloudEvolve/0.1 (0=永不消散 / 0.1=当前速度 / 1=10×速), shader 端
    // 以 k 缩放包络年龄轴 → 消散窗 22-30s/k
    float dissK = std::max(p.cloudEvolve, 0.0f) / 0.1f;
    cbT.r0[0] = dissK;
    s_lastDissK = dissK;   // #2765 取证: cloud_trail_stats 回读诊断消费
    cbT.r0[1] = expf(-(float)dt / (float)kTrailTauDiss);   // G: 条带空洞愈合 τ
    cbT.r0[2] = 0.0f;   // 十五轮: 波前输运已删 (stamp 直接加粗到目标半径)
    cbT.r0[3] = ampCap;                   // R 幅上限 = |滑条| (G 上限=1 在 shader)
    cbT.r1[0] = (float)nMouse;
    cbT.r1[1] = 0.0f;   // pad (#2851: 旧半径场 stamp 计数随 rad pass 一并删除)
    // 风平流 uv 偏移: 与 ps_clouds 噪声域同值 (windVec = cloudWind×0.6,
    // 见下方 cb.windX) → 航迹与云层同速漂移 (十七轮实录: trail 风平流本
    // = 云 march 同值 ×0.6; #2676 曾误改 1.0× = 带漂移快于云介质 67%)
    cbT.r2[0] = st.cloudWindX * s_advectK * (float)dt / 81920.0f;
    cbT.r2[1] = st.cloudWindZ * s_advectK * (float)dt / 81920.0f;
    // (#2863二轮) AABB 随平流平移: 场非零域整体以 0.6·wind 向 +wind 漂移
    // (材料 30s 寿命内最多漂 0.6·wind·30s, 远超 trailAabbExtend 固定 512m
    // 余量), 剔除域静止则漂出材料被 march 硬比较切掉 = 屏幕矩形硬边(与
    // 滑动速度无关)。AABB 与场同速**平移**(非四向外扩): 恒覆盖材料当前
    // 位置域且不无界增长(新代际 stamp 域由 trailAabbExtend 沉积并集);
    // march 显示域=平移后 AABB−off(off≤0.6·wind·周期) ⊆ 512m 固定余量内。
    // 平移越界 clamp 域界(±40.96km, 场 CLAMP 采样语义一致)。
    float advX = st.cloudWindX * s_advectK * (float)dt;
    float advZ = st.cloudWindZ * s_advectK * (float)dt;
    s_trailAabbMin[0] = (std::max)(s_trailAabbMin[0] + advX, -40960.0f);
    s_trailAabbMax[0] = (std::min)(s_trailAabbMax[0] + advX, 40960.0f);
    s_trailAabbMin[1] = (std::max)(s_trailAabbMin[1] + advZ, -40960.0f);
    s_trailAabbMax[1] = (std::min)(s_trailAabbMax[1] + advZ, 40960.0f);
    // 消散湍流: 图案时间 (wrap 512s 防大数值 hash 精度劣化) + 帧步长
    cbT.r2[2] = (float)std::fmod(now, 512.0);
    cbT.r2[3] = (float)dt;
    // (#2865) 命中块位图有效期 = live 窗 (与 cb.trailLive[1] 同式): 超期材质已随
    // 周期块烘焙, 不再需要 show 即时重 march。#2872: 位图与其有效期改由
    // trailFootDirtBuild 每帧按材质当前 dome 位置重建 (frame() dome 段调用)。
    int src = s_trailCur, dst = 1 - s_trailCur;
    // 场 pass (RGBA16F: 生成/驱散幅 + 年龄)
    ID3D11ShaderResourceView* srvField[1] = { s_trail[src].srv };
    drawQuad(s_trail[dst].rtv, kTrailRes, kTrailRes, s_psTrail, srvField, 1,
             s_cbTrail, &cbT, sizeof(cbT));
    s_trailCur = dst;
    // (#2870) 生成链双 pass (78aed96 式): 生成场 (R=生成幅/B=年龄, 世界XZ 圆盘
    // stamp) + 半径记录场 (R=沉积半径, 风平流粘滞); 共用 cbG (r1.x=生成计数/
    // r1.y=半径计数), 平流同 0.6·wind 世界XZ 域; 生成场+半径场同步 ping-pong。
    if (s_psTrailGen && s_psTrailRad && s_trailGen[0].tex) {
        cbG.r0[0] = cbT.r0[0];      // dissK (#2765 消散速度系数)
        cbG.r0[1] = cbT.r0[1];      // decayG (生成场 G 空转, 填同值保布局)
        cbG.r0[2] = 0.0f;
        cbG.r0[3] = cbT.r0[3];      // ampCap
        cbG.r1[0] = (float)nGen;
        cbG.r1[1] = (float)nGen;    // 半径场 stamp 数 (同生成 stamp)
        cbG.r2[0] = cbT.r2[0];      // 风平流 (kCloudAdvectK 世界XZ 域同源)
        cbG.r2[1] = cbT.r2[1];
        cbG.r2[2] = cbT.r2[2];      // 湍流时间
        cbG.r2[3] = cbT.r2[3];      // dt
        int srcG = s_trailGenCur, dstG = 1 - s_trailGenCur;
        ID3D11ShaderResourceView* srvGen[1] = { s_trailGen[srcG].srv };
        drawQuad(s_trailGen[dstG].rtv, kTrailRes, kTrailRes, s_psTrailGen,
                 srvGen, 1, s_cbTrailGen, &cbG, sizeof(cbG));
        ID3D11ShaderResourceView* srvRad[1] = { s_trailRad[srcG].srv };
        drawQuad(s_trailRad[dstG].rtv, kTrailRes, kTrailRes, s_psTrailRad,
                 srvRad, 1, s_cbTrailGen, &cbG, sizeof(cbG));
        s_trailGenCur = dstG;
        // 生成场 AABB 随平流平移 (同 s_trailAabb 逻辑, 材料风漂域内恒覆盖)
        s_trailGenAabbMin[0] = (std::max)(s_trailGenAabbMin[0] + advX, -40960.0f);
        s_trailGenAabbMax[0] = (std::min)(s_trailGenAabbMax[0] + advX, 40960.0f);
        s_trailGenAabbMin[1] = (std::max)(s_trailGenAabbMin[1] + advZ, -40960.0f);
        s_trailGenAabbMax[1] = (std::min)(s_trailGenAabbMax[1] + advZ, 40960.0f);
    }
}

// ── #2765 场回读统计 (诊断, sky RPC cloud_trail_stats): staging 拷贝活场 →
// CPU 遍历 R 通道 (带幅) / B 通道 (生成年龄) — 判定 k=0 时场是否仍在衰减。
// 2048²×RGBA16F=16MB 一次性回读 ~5ms + 遍历 ~30ms, 仅 RPC 调用时发生。
static float trailH2F(unsigned short h) {
    unsigned s = (unsigned)(h >> 15) << 31;
    unsigned e = (h >> 10) & 0x1F;
    unsigned m = h & 0x3FF;
    unsigned f;
    if (e == 0) f = m << 13;                    // 次正规/0
    else if (e == 31) f = 0x7F800000 | (m << 13);   // inf/nan
    else f = ((e + 112) << 23) | (m << 13);     // 规格数
    *(unsigned*)&f |= s;
    float out;
    memcpy(&out, &f, 4);
    return out;
}
static std::string trailFieldStatsJson() {
    char buf[512];
    if (!g_dx11.device || !g_dx11.context || !s_trail[0].tex)
        return "{\"ok\":false,\"err\":\"no-device-or-rt\"}";
    D3D11_TEXTURE2D_DESC td = {};
    s_trail[s_trailCur].tex->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* stg = nullptr;
    if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &stg)) || !stg)
        return "{\"ok\":false,\"err\":\"staging-create\"}";
    g_dx11.context->CopyResource(stg, s_trail[s_trailCur].tex);
    D3D11_MAPPED_SUBRESOURCE mp = {};
    long long area = 0, areaG = 0;
    float maxR = 0.0f, sumR = 0.0f, sumAge = 0.0f, maxAge = 0.0f;
    float maxG = 0.0f, sumG = 0.0f, maxAgeY = 0.0f;
    if (SUCCEEDED(g_dx11.context->Map(stg, 0, D3D11_MAP_READ, 0, &mp))) {
        const unsigned short* px = (const unsigned short*)mp.pData;
        long long n = (long long)td.Width * td.Height;
        for (long long i = 0; i < n; i++) {
            float r = trailH2F(px[i * 4 + 0]);
            float g = trailH2F(px[i * 4 + 1]);
            if (g > 0.05f) { areaG++; if (g > maxG) maxG = g; sumG += g; }
            float ay = trailH2F(px[i * 4 + 3]);
            if (ay > maxAgeY) maxAgeY = ay;
            if (r <= 0.1f) continue;
            area++;
            if (r > maxR) maxR = r;
            float a = trailH2F(px[i * 4 + 2]);
            sumR += r;
            sumAge += a;
            if (a > maxAge) maxAge = a;
        }
        g_dx11.context->Unmap(stg, 0);
    }
    stg->Release();
    double areaPct = 100.0 * (double)area / (4194304.0);
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"k\":%.4f,\"trailOn\":%s,\"area\":%lld,"
             "\"areaPct\":%.4f,\"maxR\":%.3f,\"meanR\":%.3f,"
             "\"meanAge\":%.1f,\"maxAge\":%.1f,"
             "\"areaG\":%lld,\"maxG\":%.3f,\"meanG\":%.4f,\"maxAgeY\":%.1f}",
             s_lastDissK, s_trailOn ? "true" : "false", area, areaPct, maxR,
             area ? sumR / (float)area : 0.0f,
             area ? sumAge / (float)area : 0.0f, maxAge,
             areaG, maxG, areaG ? sumG / (float)areaG : 0.0f, maxAgeY);
    return buf;
}

} // namespace

// #2762 天体交互公开实现 (帧快照/星表在上方匿名段内, 同 TU 可见) —
// 匿名 namespace 内部链接不可导出, 公开 API 须在 dx11sky 直属段。
// 天体盘命中 (滚轮缩放消费): 鼠标 DX px → 0=无 1=太阳 2=月亮;
// diskPxOut=命中天体当前盘半径屏幕 px (px→度换算参考)
int skyBodyHitTest(float mx, float my, float* diskPxOut) {
    if (!s_hit.valid) return 0;
    const weather::Params& p = weather::params();
    auto hitDisk = [&](const float dir[3], float diskDeg) -> bool {
        float px, py;
        if (!skyDirToScreen(dir, s_hit, px, py)) return false;
        float rPx = diskDeg * (std::max)(s_hit.xf.dh, 1.0f) /
                    (s_hit.fovV * 57.2957795f) * 0.5f;   // 盘半径 px (直径度→px)
        float dist = sqrtf((mx - px) * (mx - px) + (my - py) * (my - py));
        if (diskPxOut) *diskPxOut = rPx;
        return dist < (std::max)(rPx * 1.1f, 12.0f) + 6.0f;   // 放宽点击域
    };
    if (hitDisk(s_hit.sunDir, p.sunDiskSize)) return 1;
    if (s_hit.moonDir[1] > -0.05f && hitDisk(s_hit.moonDir, p.moonDiskSize))
        return 2;
    return 0;
}

// #2887: ps_sky.hlsl skHash12 的 C++ 逐位复刻 (星表星密度门控 hover 同步;
// 输入含负值 — HLSL frac = x - floor(x) 语义)
static float skyHash12(float px, float py) {
    auto fr = [](float v) { return v - floorf(v); };
    float p3x = fr(px * 0.1031f), p3y = fr(py * 0.1031f), p3z = p3x;  // p.xyx
    float d = p3x * (p3y + 33.33f) + p3y * (p3z + 33.33f) +
              p3z * (p3x + 33.33f);
    p3x += d; p3y += d; p3z += d;
    return fr((p3x + p3y) * p3z);
}

// #2793 星/行星命中 (即时 hover 信息消费): 鼠标 DX px → true + textOut=
// 本地化 "星名 · 星座" (行星无星座), conOut=星座idx+1 (行星=0);
// 激活半径 = max(3px, 2.1·σpx+1) (渲染光晕边界外扩, 下限 3px — 风主令);
// 仅实际渲染亮度 >20% 时命中 (与 ps_sky.hlsl 全链同式复刻):
//   L = 1.15(core峰)·amp(mag)·min(starInt,1)·(1-dayF)²·horizExt·astroExt
//   disp = pow(ACES(L·exposure), 1/2.2) > 0.2 — 白天/暮光/浊雾中星不可见
//   时 hover 自然失活 (云遮蔽 occ 属逐像素局部量, CPU 不复刻)
bool skyAstroHitTest(float mx, float my, std::string& textOut, int* conOut) {
    if (!s_hit.valid || s_hit.starInt <= 0.05f) return false;
    // 点尺寸σpx (ps_sky.hlsl 同式, σ 单位=显示像素); 恒星: #3032 跟随
    // 图片缩放 — saturate(dh/2160) 4K 满尺寸封顶 (大图=原最大像素数);
    // 下限 σ=0.25px = 星点最小 1 个显示像素 (能量集中单像素, 邻域
    // exp(-8)≈0.3%); 行星: #2887 风主令跟随图片缩放 (放大也变大,
    // 与月亮盘 rPx∝dh 同语义) — 两域分离
    const float sigImgK = (std::min)(1.0f, s_hit.xf.dh / 2160.0f);
    const float sigIntK = 0.25f + 0.375f * s_hit.starInt;
    const float sigScaleP = (s_hit.xf.dh / 512.0f) * sigIntK;   // 行星
    auto sigPxOf = [sigImgK, sigIntK](float mag) -> float {
        float s = (mag < 2.5f)
            ? 1.30f + (0.95f - 1.30f) * (std::max)(0.0f, (std::min)(1.0f, (mag + 1.5f) / 4.0f))
            : 0.95f + (0.55f - 0.95f) * (std::max)(0.0f, (std::min)(1.0f, (mag - 2.5f) / 3.5f));
        return (std::max)(s * sigImgK, 0.25f) * sigIntK;
    };
    // #2795 性能: 鼠标逆投影→天空方向 m; 每星仅 dot(sd, R·m)>cos(angR)
    // 预筛 (~5 flop), 命中锥内星才走 disp(exp+2pow)+投影(4×三角)完整链。
    // 等价性: 屏距 ≤hitR(<4px 恒成立)的星与 m 的真实角距
    // ≤√(Δyaw²+Δpitch²) ≤√2·hitR·max(fovH/dw, fovV/dh), 预筛角取该上界
    // ×2 保守 — 只可能多放行不可能漏, 放行者仍走原判定, 结果与全量一致。
    const float asp = s_hit.xf.dw / (std::max)(s_hit.xf.dh, 1e-4f);
    const float fovH_ =
        2.0f * atanf(tanf(s_hit.fovV * 0.5f) * (std::max)(asp, 1e-4f));
    const float mdx = mx - s_hit.xf.cx, mdy = my - s_hit.xf.cy;
    const float mlx = s_hit.xf.cosR * mdx + s_hit.xf.sinR * mdy;   // skyDirToScreen
    const float mly = -s_hit.xf.sinR * mdx + s_hit.xf.cosR * mdy;  // 末段旋转之逆
    const float mu = mlx / (std::max)(s_hit.xf.dw, 1e-4f) + 0.5f;
    const float mv = mly / (std::max)(s_hit.xf.dh, 1e-4f) + 0.5f;
    const float mYaw = (mu - 0.5f) * fovH_;
    const float mPitch = (s_hit.horizonV - mv) * s_hit.fovV;
    const float m[3] = { sinf(mYaw) * cosf(mPitch), sinf(mPitch),
                         cosf(mYaw) * cosf(mPitch) };
    float Rm[3];   // R·m: dot(sd,Rm)==dot(Rᵀ·sd,m)==dot(wd,m)
    for (int j = 0; j < 3; j++)
        Rm[j] = s_hit.rot[j][0] * m[0] + s_hit.rot[j][1] * m[1] +
                s_hit.rot[j][2] * m[2];
    const float radPerPx = (std::max)(
        fovH_ / (std::max)(s_hit.xf.dw, 1e-4f),
        s_hit.fovV / (std::max)(s_hit.xf.dh, 1e-4f));
    // 预筛角: 恒星 hitR 上界 4px; 行星 hitR 随缩放放大 (#2887), 取 max
    const float hitRP = 2.1f * 0.21f * sigScaleP + 1.0f;
    const float cosAngR = cosf(2.0f * 1.4143f *
                               (std::max)(4.0f, hitRP) * radPerPx);
    float bestD2 = 1e18f;
    int bestStar = -1;             // kStars 索引 (命中星)
    // #2793 (风主令) hover 覆盖全部星表恒星 (非仅 140 颗命名星 — 暗星
    // 触发率过低); 无星座(con=255)且无英文名的星不响应; 命名星显示
    // "星名·星座", 暗星显示"星座名", 无星座命名星显示英文名。
    // 9069 星; #2795: 命中锥预筛后每星 ~15ns (星表索引+锚定指针+dot),
    // 完整判定链仅锥内存活星 (~0-2 颗) 执行
    const int kStarN = (int)(sizeof(kStars) / sizeof(kStars[0]));
    static_assert(sizeof(kStarNamed) / sizeof(kStarNamed[0]) ==
                      sizeof(kStars) / sizeof(kStars[0]),
                  "kStarNamed must match kStars");
    // #2887 (风主令#14642): 星表星密度门控 hover 同步 (与 ps_sky.hlsl 同式
    // 同哈希) — 未渲染暗星不响应, 名实相符; 骨干星 mag≤4.5 豁免
    const float dsD = (std::min)(s_hit.xf.dh / 2160.0f, 1.0f);
    const float dsA = dsD * dsD;
    for (int i = 0; i < kStarN; i++) {
        const unsigned char con = kStarCon[i];
        const unsigned short nm = kStarNamed[i];
        if (con >= 88 && nm == 0xFFFF) continue;   // 无星座无名 → 不响应
        const StarDef& ns = kStars[i];
        // #2793 (风主令): 获取 GPU 同源锚定方向 — 不重算
        const float* sd = nullptr;
        if (!starAnchoredDir(i, &sd)) continue;
        // #2887: 渲染密度门控同式 (sd 为 GPU 同源锚定方向, 与 shader
        // starBuf 存储同值 → 哈希逐位一致)
        if (ns.mag > 4.5f && skyHash12(sd[0] * 127.1f + sd[2] * 311.7f,
                                       sd[1] * 269.5f + sd[2] * 183.3f) > dsA)
            continue;
        // #2795 鼠标命中锥外 → 完整判定 (半径/投影/mask) 必败, 跳过
        if (sd[0] * Rm[0] + sd[1] * Rm[1] + sd[2] * Rm[2] < cosAngR)
            continue;
        float ax[3] = { sd[0], sd[1], sd[2] };
        float wd[3];
        for (int j = 0; j < 3; j++)     // #2793 wd=Rᵀ·sd — 与 GPU 星点渲染
            wd[j] = s_hit.rot[0][j] * ax[0] + s_hit.rot[1][j] * ax[1] +   // 位置同式 (rq=R·rd=sd
                    s_hit.rot[2][j] * ax[2];                             // 之逆; 旧 R·sd=分裂根因)
        if (astroRenderDisp(astroAmpOf(ns.mag), wd) < 0.2f) continue;
        float px, py;
        if (!skyDirToScreen(wd, s_hit, px, py)) continue;
        // 天空 mask 内才可 hover (mask 外星空未渲染; containsUV 位图查
        // 表 O(1); #2795 仅命中锥内存活星执行到此处)
        float uu = 0.5f + atan2f(wd[0], wd[2]) / fovH_;
        float vv = s_hit.horizonV -
                   asinf((std::max)(-1.0f, (std::min)(1.0f, wd[1]))) / s_hit.fovV;
        if (!fxcurvemask::containsUV(fxcurvemask::Slot::Sky, uu, vv)) continue;
        float hitR = (std::max)(3.0f, 2.1f * sigPxOf(ns.mag) + 1.0f);
        float dx = mx - px, dy = my - py;
        float d2 = dx * dx + dy * dy;
        if (d2 < hitR * hitR && d2 < bestD2) { bestD2 = d2; bestStar = i; }
    }
    int bestPlanet = -1;
    for (int i = 0; i < 4; i++) {   // 行星: σ=1.05px (ps_sky.hlsl 同步)
        const float* pd = s_hit.planetDir[i];
        // #2795 同星循环的鼠标命中锥预筛: pd 为 wd 世界方向 (Rᵀ·p,
        // 4196), 与鼠标逆投影方向 m 同系 → 直接 dot(pd, m); 星 sd 为
        // 天球系才需 dot(sd, R·m)=dot(wd,m)。旧误用 Rm = 天球系×世界
        // 系错配点积, 天球旋转后恒失败 → 行星 hover 失效 (#2887)
        if (pd[0] * m[0] + pd[1] * m[1] + pd[2] * m[2] < cosAngR)
            continue;
        if (astroRenderDisp(1.75f * kPlanets[i].amp, pd) < 0.2f)
            continue;
        float uu = 0.5f + atan2f(pd[0], pd[2]) / fovH_;
        float vv = s_hit.horizonV -
                   asinf((std::max)(-1.0f, (std::min)(1.0f, pd[1]))) / s_hit.fovV;
        if (!fxcurvemask::containsUV(fxcurvemask::Slot::Sky, uu, vv)) continue;
        float px, py;
        if (!skyDirToScreen(s_hit.planetDir[i], s_hit, px, py)) continue;
        float dx = mx - px, dy = my - py;
        float d2 = dx * dx + dy * dy;
        float hitR = (std::max)(3.0f, 2.1f * 0.21f * sigScaleP + 1.0f);  // #2887 行星0.21σ(×0.3令)+跟随缩放
        if (d2 < hitR * hitR && d2 < bestD2) {
            bestD2 = d2; bestPlanet = i; bestStar = -1;
        }
    }
    if (bestPlanet >= 0) {
        textOut = astroNameText(kPlanetNamesZh[bestPlanet],
                                kPlanetNamesEn[bestPlanet]);
        if (conOut) *conOut = 0;                 // 行星无星座
        return true;
    }
    if (bestStar >= 0) {
        const unsigned char con = kStarCon[bestStar];
        const unsigned short nm = kStarNamed[bestStar];
        if (con < 88) {
            std::string conName = astroNameText(kCons[con].zh, kCons[con].en);
            // #13708-2 (风主令): 星座名在前, 恒星名在后
            textOut = (nm != 0xFFFF)
                ? conName + " · " +
                  astroNameText(kNamedStars[nm].zh, kNamedStars[nm].en)
                : conName;
            if (conOut) *conOut = (int)con + 1;
        } else {
            // #2793 (风主令) 无星座命名星: 显示英文名
            textOut = astroNameText(kNamedStars[nm].zh, kNamedStars[nm].en);
            if (conOut) *conOut = 0;
        }
        return true;
    }
    return false;
}

// #2793 悬停状态注入 (input_handler 每帧; 主线程)
void setAstroHover(int conIdx1, const char* text, float mx, float my) {
    s_astroHoverCon = (conIdx1 >= 1 && conIdx1 <= 88) ? conIdx1 : 0;
    s_astroHoverOn = s_astroHoverCon >= 0 && text != nullptr && text[0] != '\0';
    s_astroHoverX = mx;
    s_astroHoverY = my;
    if (text) {
        strncpy_s(s_astroHoverText, sizeof(s_astroHoverText) - 1, text, _TRUNCATE);
    } else {
        s_astroHoverText[0] = '\0';
    }
}


// #2663 3D轨迹注入公开实现 (dx11sky 直属; ring 静态量在上方匿名段内,
// 同 TU 可见)。任意线程安全; ring(16) 满丢弃。
void trailSplatInject(float wx, float wz, float radiusM, float strength) {
    if (radiusM <= 0.0f || strength == 0.0f) return;
    AcquireSRWLockExclusive(&s_trailInjLock);
    if (s_trailInjN < 16) s_trailInj[s_trailInjN++] = {wx, wz, radiusM, strength};
    ReleaseSRWLockExclusive(&s_trailInjLock);
}

// #2730 E2E 笔迹注入实现 (sky RPC 调用; 任意线程安全)
void cloudTrailPathPoint(float imgU, float imgV, int frames) {
    AcquireSRWLockExclusive(&s_ovLock);
    s_ov.u = imgU; s_ov.v = imgV; s_ov.kind = 1;
    s_ov.frames = frames > 0 ? frames : 0;
    ReleaseSRWLockExclusive(&s_ovLock);
}
void cloudTrailMouseOverride(float dxPx, float dyPx, int frames) {
    AcquireSRWLockExclusive(&s_ovLock);
    s_ov.x = dxPx; s_ov.y = dyPx; s_ov.kind = 0;
    s_ov.frames = frames > 0 ? frames : 0;
    ReleaseSRWLockExclusive(&s_ovLock);
}
int cloudTrailStampCount() { return s_lastStampN; }

// #2765 场回读统计 (诊断, sky RPC cloud_trail_stats; 主线程调用)
std::string cloudTrailFieldStats() { return trailFieldStatsJson(); }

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

// #2793 全星座显示模式开关 (Alt+C action / env RPC 写; 主线程)
void setConstellShowAll(bool on) {
    s_showAllCons.store(on, std::memory_order_relaxed);
}
bool getConstellShowAll() {
    return s_showAllCons.load(std::memory_order_relaxed);
}

// ── #2793 悬停星座交互显示 (renderer 渲染段每帧调用, ImGui 前景层) ──
//   #2793 连线纯 GPU (风主令: ps_sky.hlsl conLineBuf t14/t15, 端点=starBuf
//   同源锚定方向 ×Rᵀ — 与星点渲染同一坐标系分毫不差);
//   本函数仅文字 UI: 鼠标旁即时名称 (黑底圆角+描边金字, 同 toast 样式);
//   全显 (Alt+C): 星座名称标签 (锚=连线节点最亮星)+行星名。
void drawAstroOverlay() {
    // env 惰性注册 (RPC/lua 可控: weather.constellationShowAll)
    static bool s_envDone = false;
    if (!s_envDone) {
        s_envDone = true;
        Env::instance().registerBool(
            "weather.constellationShowAll",
            [] { return s_showAllCons.load(std::memory_order_relaxed); },
            [](bool v) { s_showAllCons.store(v, std::memory_order_relaxed); },
            "#2793 全星座显示 (Alt+C): 所有星座连线+名称+星座星加倍+行星名");
    }
    const bool showAll = s_showAllCons.load(std::memory_order_relaxed);
    if (!s_astroHoverOn && !showAll) return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const int N = (int)(sizeof(kStars) / sizeof(kStars[0]));
    // kStars 索引 → 屏幕 (锚定→世界→投影; 与 GPU 星点渲染同链)。
    // #2793 Rᵀ 根修: GPU 星点渲染位置 rq=R·rd=sd → rd=Rᵀ·sd; 旧 R·sd
    // 落入行星系 = 连线/hover 与星点分裂根源 (风主令#13706)。
    // outWd=世界方向; gate=true 时要求: ①星点实际渲染亮度>20%
    // ②图片UV 在天空 mask 内 (fxcurvemask CPU 查询) — mask 外区域
    // (图片下部非天空区) 星空根本没渲染, 标签不得出现 (风主令:
    // 全显标签画到建筑区 = 混乱根修)
    auto projStar = [&](int si, ImVec2& out, float* outWd = nullptr,
                        bool gate = false) -> bool {
        if (si < 0 || si >= N) return false;
        const StarDef& s = kStars[si];
        // #2793 (风主令): 获取 GPU 同源锚定方向 — 不重算 (kStarAlign·eq)
        const float* sd = nullptr;
        if (!starAnchoredDir(si, &sd)) return false;
        float ax[3] = { sd[0], sd[1], sd[2] }, wd[3];
        for (int i = 0; i < 3; i++)     // wd = Rᵀ·sd (与星点同式)
            wd[i] = s_hit.rot[0][i] * ax[0] + s_hit.rot[1][i] * ax[1] +
                    s_hit.rot[2][i] * ax[2];
        if (outWd) memcpy(outWd, wd, sizeof(float) * 3);
        // 图片UV (与 skyDirToScreen 同式; mask CPU 查询)
        float asp = s_hit.xf.dw / (std::max)(s_hit.xf.dh, 1e-4f);
        float fovH_ = 2.0f * atanf(tanf(s_hit.fovV * 0.5f) * (std::max)(asp, 1e-4f));
        float uu = 0.5f + atan2f(wd[0], wd[2]) / fovH_;
        float vv = s_hit.horizonV - asinf((std::max)(-1.0f, (std::min)(1.0f, wd[1]))) /
                   s_hit.fovV;
        if (uu < 0.0f || uu > 1.0f || vv < 0.0f || vv > 1.0f) return false;
        if (gate && !fxcurvemask::containsUV(fxcurvemask::Slot::Sky, uu, vv))
            return false;   // 天空 mask 外 → 星空未渲染区
        if (gate && astroRenderDisp(astroAmpOf(s.mag), wd) < 0.2f)
            return false;   // 星点不可见 (白天/浊雾)
        float px, py;
        if (!skyDirToScreen(wd, s_hit, px, py)) return false;
        out = ImVec2(px, py);
        return true;
    };
    // 全显模式名称标签 (连线/星点σ×2 均已 GPU: ps_sky.hlsl conLineBuf
    // + hoverCon; 本函数仅文字 UI — 鼠标旁即时名称/全显星座名+行星名)
    if (s_hit.valid && showAll) {
        // 每星座连线节点最亮星 = 名称标签锚 (惰性算一次)
        static int s_anchor[88] = {};
        static bool s_anchorDone = false;
        if (!s_anchorDone) {
            s_anchorDone = true;
            float aMag[88];
            for (int i = 0; i < 88; i++) { s_anchor[i] = -1; aMag[i] = 1e9f; }
            for (const ConLine& L : kConLines) {
                if (L.a < N && kStars[L.a].mag < aMag[L.con]) {
                    aMag[L.con] = kStars[L.a].mag;
                    s_anchor[L.con] = L.a;
                }
                if (L.b < N && kStars[L.b].mag < aMag[L.con]) {
                    aMag[L.con] = kStars[L.b].mag;
                    s_anchor[L.con] = L.b;
                }
            }
        }
        // 全显模式: 星座名称标签 (锚星上方, 0.85× 字号) + 行星名
        {
            ImFont* font = ImGui::GetFont();
            const float fontSize = ImGui::GetFontSize() * 0.85f;   // 1.92 API
            for (int i = 0; i < 88; i++) {
                if (s_anchor[i] < 0) continue;
                ImVec2 p;
                if (!projStar(s_anchor[i], p, nullptr, true)) continue;
                std::string txt = astroNameText(kCons[i].zh, kCons[i].en);
                ImVec2 ts = ImGui::CalcTextSize(txt.c_str());
                ImVec2 tp(p.x - ts.x * 0.425f, p.y - ts.y * 0.85f - 4.0f);
                for (int dx = -1; dx <= 1; dx++)
                    for (int dy = -1; dy <= 1; dy++) {
                        if (dx == 0 && dy == 0) continue;
                        dl->AddText(font, fontSize,
                                    ImVec2(tp.x + (float)dx, tp.y + (float)dy),
                                    IM_COL32(0, 0, 0, 190), txt.c_str());
                    }
                dl->AddText(font, fontSize, tp, IM_COL32(190, 220, 255, 230), txt.c_str());
            }
            for (int i = 0; i < 4; i++) {   // 行星名标签 (行星盘上方)
                if (astroRenderDisp(1.75f * kPlanets[i].amp,
                                    s_hit.planetDir[i]) < 0.2f)
                    continue;   // 行星不可见不画
                const float* pd = s_hit.planetDir[i];
                float asp = s_hit.xf.dw / (std::max)(s_hit.xf.dh, 1e-4f);
                float fovH_ = 2.0f * atanf(tanf(s_hit.fovV * 0.5f) *
                                           (std::max)(asp, 1e-4f));
                float uu = 0.5f + atan2f(pd[0], pd[2]) / fovH_;
                float vv = s_hit.horizonV -
                           asinf((std::max)(-1.0f, (std::min)(1.0f, pd[1]))) /
                           s_hit.fovV;
                if (!fxcurvemask::containsUV(fxcurvemask::Slot::Sky, uu, vv))
                    continue;   // 天空 mask 外
                float px, py;
                if (!skyDirToScreen(s_hit.planetDir[i], s_hit, px, py)) continue;
                std::string txt = astroNameText(kPlanetNamesZh[i],
                                                kPlanetNamesEn[i]);
                ImVec2 ts = ImGui::CalcTextSize(txt.c_str());
                ImVec2 tp(px - ts.x * 0.5f, py - ts.y - 6.0f);
                for (int dx = -1; dx <= 1; dx++)
                    for (int dy = -1; dy <= 1; dy++) {
                        if (dx == 0 && dy == 0) continue;
                        dl->AddText(ImVec2(tp.x + (float)dx, tp.y + (float)dy),
                                    IM_COL32(0, 0, 0, 190), txt.c_str());
                    }
                dl->AddText(tp, IM_COL32(255, 230, 160, 235), txt.c_str());
            }
        }
    }
    // hover 名称标签 (鼠标右下偏移; 越界自动翻转到左上)
    if (!s_astroHoverOn || s_astroHoverText[0] == '\0') return;
    const ImVec2 tp0 = ImGui::CalcTextSize(s_astroHoverText);
    ImVec2 disp = ImGui::GetIO().DisplaySize;
    float pad = 8.0f;
    ImVec2 tp(s_astroHoverX + 16.0f, s_astroHoverY + 18.0f);
    if (tp.x + tp0.x + pad * 2 > disp.x) tp.x = s_astroHoverX - 16.0f - tp0.x - pad * 2;
    if (tp.y + tp0.y + pad * 2 > disp.y) tp.y = s_astroHoverY - 18.0f - tp0.y - pad * 2;
    dl->AddRectFilled(tp, ImVec2(tp.x + tp0.x + pad * 2, tp.y + tp0.y + pad * 2),
                      IM_COL32(0, 0, 0, 200), 8.0f);
    dl->AddRect(tp, ImVec2(tp.x + tp0.x + pad * 2, tp.y + tp0.y + pad * 2),
                IM_COL32(128, 128, 128, 220), 8.0f, 0, 1.0f);
    ImVec2 textPos(tp.x + pad, tp.y + pad);
    for (int dx = -1; dx <= 1; dx++)
        for (int dy = -1; dy <= 1; dy++) {
            if (dx == 0 && dy == 0) continue;
            dl->AddText(ImVec2(textPos.x + (float)dx, textPos.y + (float)dy),
                        IM_COL32(0, 0, 0, 220), s_astroHoverText);
        }
    dl->AddText(textPos, IM_COL32(255, 215, 0, 255), s_astroHoverText);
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
    if (psTrail) psTrail->Release();       // #2663 云轨迹场更新PS
    if (psTrailGen) psTrailGen->Release();  // (#2870) 生成链
    if (psTrailRad) psTrailRad->Release();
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
    tasks.reserve(8); dst.reserve(8); names.reserve(8);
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
    // #2663 云轨迹交互族 (文件源, 可选: 失败保留旧=交互停用)
    {
        std::string psTrailSrc;
        if (shaderMgr::getSourceCopy("hlsl/sky/ps_cloud_trail.hlsl", "sky",
                                     psTrailSrc))
            add(psTrailSrc.c_str(), "ps_5_0", &b.psTrail, "ps_cloud_trail");
        // (#2870) 生成链: 生成场 pass (78aed96 式世界XZ 圆盘) + 半径记录场
        std::string psTrailGenSrc, psTrailRadSrc;
        if (shaderMgr::getSourceCopy("hlsl/sky/ps_cloud_trail_gen.hlsl", "sky",
                                     psTrailGenSrc))
            add(psTrailGenSrc.c_str(), "ps_5_0", &b.psTrailGen,
                "ps_cloud_trail_gen");
        if (shaderMgr::getSourceCopy("hlsl/sky/ps_cloud_trail_rad.hlsl", "sky",
                                     psTrailRadSrc))
            add(psTrailRadSrc.c_str(), "ps_5_0", &b.psTrailRad,
                "ps_cloud_trail_rad");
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
    adoptOpt(b.psTrail, s_psTrail);       // #2663 云轨迹场更新 PS
    adoptOpt(b.psTrailGen, s_psTrailGen); // (#2870) 生成链场更新 PS
    adoptOpt(b.psTrailRad, s_psTrailRad); // (#2870) 半径记录场更新 PS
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

// 云噪声烘焙后台闸 (#10138): bake CPU 烘焙绝不上主线程
// (warmUp 未跑过的场景 frame() 兜底触发时)。
static std::atomic<bool> s_bakeInflight{false};
void kickBakeNoise() {
    if (s_noise3DSrv) return;   // 已烘焙
    bool idle = false;
    if (!s_bakeInflight.compare_exchange_strong(idle, true)) return;
    std::thread([] {
        bakeCloudNoise();
        s_bakeInflight.store(false);
        g_viewer.needsUpdate = true;   // 烘焙完成唤醒渲染帧
    }).detach();
}

// (#3088) 天空资产早期派发: 云噪声 CPU 烘焙。不碰设备(上传经 mainThreadPost
// 主线程执行, 设备未就绪时重投等待), 故可在 DX11 初始化之前的窗口段 kick,
// 与 WARP 先行图/解码并行 — 天空就绪不再串行等待 DX11 初始化与出图链。
// shader 首编不在这里派发: 源需 hotreload::init 注册后才可得, 过早 kickBgCompile
// 会空耗 triedGen(编译不到东西)反而把换装推给热重载周期(实测推迟 ~0.8s),
// 故 shader 首编改在 hotreload::init 完成后派发 (main_dx11.cpp)。
void kickEarlyAssets() {
    if (aq::effectsDisabled()) return;   // 弱 GPU 特效禁用 → 不白烧 CPU
    kickBakeNoise();
}

void warmUpForFirstFrame() {
    if (!g_dx11.device || !g_dx11.context) return;
    s_warmPending.store(true, std::memory_order_release);
    double t0 = platformGetTime();
    ensureMicroBuf();   // (#3082) 微星表后台生成提前 kick (frame() 兜底幂等)
    kickBgCompile();   // #10138 首编后台派发(主线程/本线程都不做秒级编译)
    kickBakeNoise();   // (#3088) 非阻塞派发 (旧 inline 使 RT 投递/gate 清除被
                       // bake 时长拖住 ~1s, 天空链激活与烘焙无法并行; kickEarlyAssets
                       // 已更早跑过本闸时此处幂等空跑)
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

// (#2865) 云影同源参数包 — ocean 云影链与天空可见云共用 show 的冻结参数域
CloudShowParams cloudShowParams() {
    CloudShowParams o;
    o.altitude = s_showSnap.altitude;
    o.thickness = s_showSnap.thickness;
    o.coverage = s_showSnap.coverage;
    o.density = s_showSnap.density;
    o.detailAmp = s_showSnap.detailAmp;
    o.evolve = s_showSnap.evolve;
    o.morph = (float)s_showSnap.morph;
    // (#2908) morphEff = 云影消费的插值演化相位: 按 crossfade 揭示进度
    // (wall-clock, 与合成端 cloudBlend 同一分母/时钟) 在 prev/show 两冻结相位
    // 间线性插值 — 云影逐帧 march 无自己的 crossfade, 直接消费冻结相位会在
    // 轮换时刻阶跃 (morph 域 3D z 轴推进后阶跃量=全周期 z 增量, 每 0.2~0.9s
    // 一次跳变); 插值后云影与天空云同节奏连续演化, 且与 dome crossfade 在轮
    // 换处双双连续 (blend 达 1 时 morphEff=show 相位, 新周期起点=prev 相位=
    // 同值)。e=0 两相位相等 → 恒定。无 prev 纹理 (首周期/重置) 兜底=show 冻
    // 结值。
    o.morphEff = (float)s_showSnap.morph;
    if (s_domeReady && s_domePrev >= 0 && s_swapT > 0.0 && s_blendDur > 1e-3) {
        double bf = std::min(1.0, (platformGetTime() - s_swapT) / s_blendDur);
        o.morphEff = (float)(s_prevSnap.morph +
                             (s_showSnap.morph - s_prevSnap.morph) * bf);
    }
    o.t = s_showSnap.t;
    o.advectK = s_advectK;   // (#3139) 云影平流同帽k
    return o;
}

// (#2865) 诊断状态 (sky RPC cloud_diag): frame() 内填, 只读取证用
static CloudDiag s_diag = {};
CloudDiag cloudDiag() { return s_diag; }

// (#3139九轮b 风主令#15918) 云层渲染坐标探针: staging 读回 dome show 探针
// 域 + CPU 逐位复刻 ps_sky 合成决策链 (十轮起: t20 hEff→pBase→cduv→双线性
// 采样) — RPC 轮询序列得 GPU 实际采样坐标 (cduv) 与显示内容 (a/g/b),
// 轮换跳变在坐标/内容上的暴露 = 根因实锤 (像素差分判据被否决: 截图窗口/
// 场景漂移污染)。探针域 33×33 (uvRd texel±16): 覆盖 hEff 修正后 cduv 的
// 动态范围。每调用 6 探针×1 次 CopySubresourceRegion+Map (主线程, 诊断
// 轮询 30Hz 量级成本可忽略)。
const char* cloudProbeJson() {
    static char buf[6400];
    static ID3D11Texture2D* stage = nullptr;
    static unsigned stageW = 0;
    if (!g_dx11.device || !g_dx11.context || s_domeShow < 0 ||
        !s_dome[s_domeShow].tex || s_cloudW <= 0)
        return "{\"ok\":false}";
    const int R = 48, SW = 2 * R + 1;   // 97×97 域 (低仰角 cduv 回查偏移 ~30texel)
    if (!stage || stageW != (unsigned)SW) {
        SAFE_RELEASE(stage);
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = SW; td.Height = SW; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &stage)))
            return "{\"ok\":false}";
        stageW = SW;
    }
    // 探针方向: 方位=风向自适应 (云沿风向分布; 风向±0/90/180 × 仰角 75/45/25)
    const CloudDiag& d = s_diag;
    const float altM = d.showAltMid;              // cloudAltM
    const float baseF = s_showSnap.altitude;      // cloudBaseF
    const float thickM = 2.0f * (altM - baseF);
    const float rdyFloor = 0.0002f;
    const float windAz = atan2f(-d.showWind[0], -d.showWind[1]) * 57.2957795f;
    static const float kEl[3] = { 75.0f, 45.0f, 25.0f };
    static const float kAzOff[3] = { 0.0f, 90.0f, 180.0f };
    auto octUV = [](float dx, float dy, float dz, float* uv) {
        const float kR = 0.70710678f;
        const float rx = dx * kR - dz * kR, ry = dy, rz = dx * kR + dz * kR;
        const float s1 = fabsf(rx) + fabsf(ry) + fabsf(rz) + 1e-9f;
        const float X = rx / s1, Z = rz / s1;
        uv[0] = (X + Z + 1.0f) * 0.5f;
        uv[1] = (Z + 1.0f - X) * 0.5f;
    };
    // (#3139十轮) t20 低频 hEff 场 CPU 采样 = GPU cloudHTex.Sample(samp,uv)
    // 同口径: s_hEffData 96×96 双线性, wrap 寻址 (s0=WRAP)。字段未更新期
    // 全 0 → hS=0 → 决策链回退 cloudAltM, 与 GPU 零初始化纹理行为一致。
    auto hFieldSample = [](const float* uv) -> float {
        const int N = kHEffN;
        const float fx = uv[0] * N - 0.5f, fy = uv[1] * N - 0.5f;
        const int x0f = (int)floorf(fx), y0f = (int)floorf(fy);
        const float gx = fx - x0f, gy = fy - y0f;
        auto wrap = [N](int i) { int m = i % N; return m < 0 ? m + N : m; };
        const int x0 = wrap(x0f), y0 = wrap(y0f);
        const int x1 = wrap(x0f + 1), y1 = wrap(y0f + 1);
        const float* d = s_hEffData;
        return (d[y0 * N + x0] * (1 - gx) + d[y0 * N + x1] * gx) * (1 - gy)
             + (d[y1 * N + x0] * (1 - gx) + d[y1 * N + x1] * gx) * gy;
    };
    // (#15921) lightPack 实际 GPU 值回读 (ps_sky 消费的 gloom/sunTrans 真值):
    // 满云时层遮蔽随太阳仰角 (timeOfDay 序列) 的验证判据 — 释放根除后应恒≈esc
    // 与仰角无关。2×2 RGBA32F staging 拷贝; 布局见 ps_clouds lightPack 注释。
    float packGloom = -1.0f, packSunT = -1.0f, packAmb = -1.0f,
          packGnd = -1.0f, packSun = -1.0f;
    if (s_cloudLight.tex && s_lightPackValid) {
        static ID3D11Texture2D* packStage = nullptr;
        if (!packStage) {
            D3D11_TEXTURE2D_DESC tp = {};
            tp.Width = 2; tp.Height = 2; tp.MipLevels = 1; tp.ArraySize = 1;
            tp.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            tp.SampleDesc.Count = 1; tp.Usage = D3D11_USAGE_STAGING;
            tp.BindFlags = 0; tp.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            g_dx11.device->CreateTexture2D(&tp, nullptr, &packStage);
        }
        if (packStage) {
            g_dx11.context->CopySubresourceRegion(packStage, 0, 0, 0, 0,
                                                  s_cloudLight.tex, 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE mpk = {};
            if (SUCCEEDED(g_dx11.context->Map(packStage, 0, D3D11_MAP_READ, 0, &mpk))) {
                const float* pk = (const float*)mpk.pData;
                const int pkPitch = (int)(mpk.RowPitch / 4);
                auto pk4 = [&](int x, int y, float* v) {
                    for (int k = 0; k < 4; k++) v[k] = pk[y * pkPitch + x * 4 + k];
                };
                float t0[4], t1[4], t2[4], t3[4];
                pk4(0, 0, t0); pk4(1, 0, t1); pk4(0, 1, t2); pk4(1, 1, t3);
                packGloom = t3[0];
                packSunT = t3[1];
                float amb[3] = { t0[3], t1[0], t1[1] };
                float gnd[3] = { t1[2], t1[3], t2[0] };
                packAmb = sqrtf(amb[0] * amb[0] + amb[1] * amb[1] + amb[2] * amb[2]);
                packGnd = sqrtf(gnd[0] * gnd[0] + gnd[1] * gnd[1] + gnd[2] * gnd[2]);
                packSun = sqrtf(t0[0] * t0[0] + t0[1] * t0[1] + t0[2] * t0[2]);
                g_dx11.context->Unmap(packStage, 0);
            }
        }
    }
    int n = snprintf(buf, sizeof(buf),
        "{\"ok\":true,\"timeSec\":%.4f,\"swapT\":%.4f,\"blend\":%.4f,"
        "\"ageShow\":%.4f,\"cycleDur\":%.4f,\"windAz\":%.1f,\"altM\":%.1f,"
        "\"pack\":{\"gloom\":%.4f,\"sunT\":%.4f,\"amb\":%.4f,\"gnd\":%.4f,"
        "\"sun\":%.4f},\"probes\":[",
        d.timeSec, d.swapT, d.blend, d.ageShow, d.cycleDur, windAz, altM,
        packGloom, packSunT, packAmb, packGnd, packSun);
    for (int i = 0; i < 9 && n > 0 && n < (int)sizeof(buf) - 700; i++) {
        const float el = kEl[i / 3] * 3.14159265f / 180.0f;
        const float az = (windAz + kAzOff[i % 3]) * 3.14159265f / 180.0f;
        const float rd[3] = { sinf(az) * cosf(el), sinf(el), cosf(az) * cosf(el) };
        const float rdy = (rd[1] > rdyFloor) ? rd[1] : rdyFloor;
        // 探针域中心 = oct(rd) texel
        float uvRd[2];
        octUV(rd[0], rd[1], rd[2], uvRd);
        const int tx = (int)(uvRd[0] * s_cloudW);
        const int ty = (int)(uvRd[1] * s_cloudH);
        // staging 读回 [tx-R, ty-R] 33×33 域
        D3D11_BOX box = { (UINT)(tx - R), (UINT)(ty - R), 0,
                          (UINT)(tx - R + SW), (UINT)(ty - R + SW), 1 };
        g_dx11.context->CopySubresourceRegion(stage, 0, 0, 0, 0,
                                              s_dome[s_domeShow].tex, 0, &box);
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (FAILED(g_dx11.context->Map(stage, 0, D3D11_MAP_READ, 0, &mp)))
            continue;
        const unsigned short* px = (const unsigned short*)mp.pData;
        int pitch = (int)(mp.RowPitch / 2);   // half 元素/行 (prev 复用 Map 重赋)
        auto texel = [&](int ix, int iy, float* c) {   // 域内 33×33 (i∈[0,SW))
            const unsigned short* p = px + (iy * pitch + ix * 4);
            for (int k = 0; k < 4; k++) c[k] = bakeHToF(p[k]);
        };
        // 双线性 (uv → texel 中心坐标系), 域内坐标 fx=u*W-0.5-(tx-R)
        auto bilinear = [&](const float* uv, float* c) -> bool {
            float fx = uv[0] * s_cloudW - 0.5f - (tx - R);
            float fy = uv[1] * s_cloudH - 0.5f - (ty - R);
            int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
            if (x0 < 0 || y0 < 0 || x0 > SW - 2 || y0 > SW - 2)
                return false;   // cduv 超出探针域
            float gx = fx - x0, gy = fy - y0;
            float c00[4], c10[4], c01[4], c11[4];
            texel(x0, y0, c00); texel(x0 + 1, y0, c10);
            texel(x0, y0 + 1, c01); texel(x0 + 1, y0 + 1, c11);
            for (int k = 0; k < 4; k++)
                c[k] = (c00[k] * (1 - gx) + c10[k] * gx) * (1 - gy) +
                       (c01[k] * (1 - gx) + c11[k] * gx) * gy;
            return true;
        };
        // ── CPU 复刻 ps_sky 决策链 (#3139十轮: hEff = t20 低频场, 与 GPU
        // 同口径 hEff=(hS>1)?hS:cloudAltM; 旧 per-pixel c0 g/b 查询=光影层
        // 抖动根因已废) ──
        const float hS = hFieldSample(uvRd);
        const float hEff = (hS > 1.0f) ? hS : altM;   // 真空回退中面
        float hf = 0.5f;
        if (thickM > 1e-3f) hf = (hEff - baseF) / thickM;
        if (hf < 0.0f) hf = 0.0f; if (hf > 1.0f) hf = 1.0f;
        const float agx = d.showWind[0] * d.ageShow;
        const float agz = d.showWind[1] * d.ageShow;
        float bx = rd[0] * (hEff / rdy) - agx;
        float by = rd[1] * (hEff / rdy);
        float bz = rd[2] * (hEff / rdy) - agz;
        float bl = sqrtf(bx * bx + by * by + bz * bz) + 1e-9f;
        float cduv[2];
        octUV(bx / bl, by / bl, bz / bl, cduv);
        float cs[4] = {0, 0, 0, 0};
        bool inRange = bilinear(cduv, cs);
        g_dx11.context->Unmap(stage, 0);
        // ── prev 域读回 (视觉实际显示 = lerp(prev, show, blend)):
        // crossfade 期两域各自回查采样, 混合内容序列的跳变 = 光影层抖动的
        // 渲染坐标级实锤 (prev 共用 hEff 与 show 同式, prevWind/agePrev 自己的)
        float cduvP[2] = { cduv[0], cduv[1] };
        float aP = cs[3];
        if (s_domePrev >= 0 && s_dome[s_domePrev].tex && d.blend < 0.999f) {
            const float pgx = d.prevWind[0] * d.agePrev;
            const float pgz = d.prevWind[1] * d.agePrev;
            float pbx = rd[0] * (hEff / rdy) - pgx;
            float pby = rd[1] * (hEff / rdy);
            float pbz = rd[2] * (hEff / rdy) - pgz;
            float pbl = sqrtf(pbx * pbx + pby * pby + pbz * pbz) + 1e-9f;
            octUV(pbx / pbl, pby / pbl, pbz / pbl, cduvP);
            g_dx11.context->CopySubresourceRegion(
                stage, 0, 0, 0, 0, s_dome[s_domePrev].tex, 0, &box);
            D3D11_MAPPED_SUBRESOURCE mp2 = {};
            if (SUCCEEDED(g_dx11.context->Map(stage, 0, D3D11_MAP_READ, 0, &mp2))) {
                px = (const unsigned short*)mp2.pData;
                pitch = (int)(mp2.RowPitch / 2);
                float cpv[4] = {0, 0, 0, 0};
                bilinear(cduvP, cpv);
                aP = cpv[3];
                g_dx11.context->Unmap(stage, 0);
            }
        }
        const float aDisp = aP + (cs[3] - aP) * (float)d.blend;   // 视觉显示内容
        n += snprintf(buf + n, sizeof(buf) - n,
            "%s{\"uvRd\":[%.4f,%.4f],\"hf\":%.4f,\"hEff\":%.1f,"
            "\"cduv\":[%.5f,%.5f],\"cduvP\":[%.5f,%.5f],\"inR\":%d,"
            "\"aS\":%.4f,\"aP\":%.4f,\"aD\":%.4f,\"gS\":%.4f,\"bS\":%.4f}",
            i ? "," : "", uvRd[0], uvRd[1], hf, hEff, cduv[0], cduv[1],
            cduvP[0], cduvP[1], inRange ? 1 : 0, cs[3], aP, aDisp, cs[1], cs[2]);
    }
    // 关闭 probes 数组 (shadow 字段挂在数组外 — 混入数组=非法 JSON)
    if (n > 0 && n < (int)sizeof(buf) - 2)
        n += snprintf(buf + n, sizeof(buf) - n, "]");
    // ── (#3139十轮b) 光影层探针: 复刻 ps_light cloudShadowMul (中面锚) 与
    // ps_sky sunCloudA (t20 hEff 锚) 的太阳方向遮挡查询 — show/prev 两域
    // 各自回查 + crossfade 混合后的显示序列。单域查询在轮换帧跳一周期
    // 演化 = 光影层 4Hz 抖动 (风主#15900), 修复 (两域 crossfade) 的验证判据
    // = 混合序列轮换帧无离群跳变。读回 = 太阳方向 ±R texel 窗 (查询偏移
    // |W·age| ≪ 窗域)。
    do {
        if (d.sunDirD[1] < 0.02f) break;   // 夜侧无日影
        float uvd[2];
        octUV(d.sunDirD[0], d.sunDirD[1], d.sunDirD[2], uvd);
        const int stx = (int)(uvd[0] * s_cloudW);
        const int sty = (int)(uvd[1] * s_cloudH);
        if (stx - R < 0 || sty - R < 0 || stx - R + SW > s_cloudW ||
            sty - R + SW > s_cloudH)
            break;   // 太阳方向出窗域 (wrap 角附近)
        D3D11_BOX sbox = { (UINT)(stx - R), (UINT)(sty - R), 0,
                           (UINT)(stx - R + SW), (UINT)(sty - R + SW), 1 };
        // 两锚×两域查询 uv: pB = sunDir·(anchor/sy) − wind·age (y=anchor)
        const float sy = (std::max)(d.sunDirD[1], 0.02f);
        const float hSsun = hFieldSample(uvd);
        const float hEffS = (hSsun > 1.0f) ? hSsun : altM;
        auto sunQ = [&](float anchor, const float* w, float age, float* uv) {
            float bx = d.sunDirD[0] * (anchor / sy) - w[0] * age;
            float bz = d.sunDirD[2] * (anchor / sy) - w[1] * age;
            float l = sqrtf(bx * bx + anchor * anchor + bz * bz) + 1e-9f;
            octUV(bx / l, anchor / l, bz / l, uv);
        };
        float uvM[2], uvMP[2], uvH[2], uvHP[2];
        sunQ(altM, d.showWind, d.ageShow, uvM);
        sunQ(altM, d.prevWind, d.agePrev, uvMP);
        sunQ(hEffS, d.showWind, d.ageShow, uvH);
        sunQ(hEffS, d.prevWind, d.agePrev, uvHP);
        // 窗内 .a 采样 (双线性, k=3)
        auto aAt = [&](const unsigned short* p, int pit, const float* uv,
                       float* a) -> bool {
            float fx = uv[0] * s_cloudW - 0.5f - (stx - R);
            float fy = uv[1] * s_cloudH - 0.5f - (sty - R);
            int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
            if (x0 < 0 || y0 < 0 || x0 > SW - 2 || y0 > SW - 2) return false;
            float gx = fx - x0, gy = fy - y0;
            auto t4 = [&](int ix, int iy) {
                return bakeHToF(p[(size_t)iy * pit + ix * 4 + 3]);
            };
            *a = (t4(x0, y0) * (1 - gx) + t4(x0 + 1, y0) * gx) * (1 - gy)
               + (t4(x0, y0 + 1) * (1 - gx) + t4(x0 + 1, y0 + 1) * gx) * gy;
            return true;
        };
        float oM = 0, oH = 0, oMP = 0, oHP = 0;
        g_dx11.context->CopySubresourceRegion(stage, 0, 0, 0, 0,
                                              s_dome[s_domeShow].tex, 0, &sbox);
        D3D11_MAPPED_SUBRESOURCE mps = {};
        if (SUCCEEDED(g_dx11.context->Map(stage, 0, D3D11_MAP_READ, 0, &mps))) {
            aAt((const unsigned short*)mps.pData, (int)(mps.RowPitch / 2), uvM, &oM);
            aAt((const unsigned short*)mps.pData, (int)(mps.RowPitch / 2), uvH, &oH);
            g_dx11.context->Unmap(stage, 0);
        }
        oMP = oM; oHP = oH;
        if (s_domePrev >= 0 && s_dome[s_domePrev].tex && d.blend < 0.999f) {
            g_dx11.context->CopySubresourceRegion(
                stage, 0, 0, 0, 0, s_dome[s_domePrev].tex, 0, &sbox);
            D3D11_MAPPED_SUBRESOURCE mpp = {};
            if (SUCCEEDED(g_dx11.context->Map(stage, 0, D3D11_MAP_READ, 0, &mpp))) {
                aAt((const unsigned short*)mpp.pData, (int)(mpp.RowPitch / 2),
                     uvMP, &oMP);
                aAt((const unsigned short*)mpp.pData, (int)(mpp.RowPitch / 2),
                     uvHP, &oHP);
                g_dx11.context->Unmap(stage, 0);
            }
        }
        const float occlD = oMP + (oM - oMP) * (float)d.blend;   // ps_light 显示序列
        const float occlDH = oHP + (oH - oHP) * (float)d.blend;  // sunCloudA 显示序列
        if (n > 0 && n < (int)sizeof(buf) - 400)
            n += snprintf(buf + n, sizeof(buf) - n,
                ",\"shadow\":{\"uvM\":[%.5f,%.5f],\"uvMP\":[%.5f,%.5f],"
                "\"oM\":%.4f,\"oMP\":%.4f,\"occlD\":%.4f,"
                "\"hEff\":%.1f,\"uvH\":[%.5f,%.5f],\"uvHP\":[%.5f,%.5f],"
                "\"oH\":%.4f,\"oHP\":%.4f,\"occlDH\":%.4f}",
                uvM[0], uvM[1], uvMP[0], uvMP[1], oM, oMP, occlD,
                hEffS, uvH[0], uvH[1], uvHP[0], uvHP[1], oH, oHP, occlDH);
    } while (0);
    if (n > 0 && n < (int)sizeof(buf) - 2) n += snprintf(buf + n, sizeof(buf) - n, "}");
    return buf;
}
static inline int maskPop(uint64_t m) {
    int n = 0;
    while (m) { m &= m - 1; n++; }
    return n;
}

// ── #2663 云层轨迹交互: 外部访问 ──
ID3D11ShaderResourceView* cloudTrailSrv() {
    return s_trail[0].tex ? s_trail[s_trailCur].srv : nullptr;
}
float cloudTrailOn() {
    // #2795: 场能量镜像≈0(从未划线/已排空)时报告0 — 消费端 shader
    // (海洋云影 cloudBrushOn) 跳过 trail 纹理采样; 滑条非零但场全空时
    // 2×2048² 采样/点是纯浪费。划线瞬间 energy>0 → 下帧恢复 1。
    return (s_trailOn && s_trail[0].tex && s_trailEnergy > 0.01f) ? 1.0f : 0.0f;
}
// #2730 取证: 场RT/shader 就绪态分离暴露 (定位 trailOn=false 是门控还是RT失败)
float cloudTrailRtOk() { return s_trail[0].tex ? 1.0f : 0.0f; }
float cloudTrailPsOk() { return s_psTrail ? 1.0f : 0.0f; }
float cloudTrailWant() { return s_trailOn ? 1.0f : 0.0f; }
float cloudTrailRodDev() {
    return trailRodDev(weather::params());   // #2851 族别竖向发育量 (云影诊断同步)
}

// ── #2669 烟雾3D体积云: 云噪声3D资产共享 ──
ID3D11ShaderResourceView* noise3DSrvLazy() {
    if (!s_noise3DSrv) kickBakeNoise();   // CAS幂等闸; 后台烘焙+主线程上传渐次就绪
    return s_noise3DSrv;
}
ID3D11SamplerState* noise3DSampler() {
    return s_samp3D;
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
        if (dtp > 0.0 && dtp < 1.0) {
            // #2589 风主令#12268: 速率×6 (0.025→0.15; #2908 语义=噪声z轴坐标,
            // e=1 时 z 推进 0.45/s → 形态显著变化 ~2.2s)
            double rateK = 1.0;
            // (#3139) 推进速率按上轮实测周期反比钳制: 预算拉伸(e 高时块率
            // 超预算)或 e 瞬变期, 实际周期 > 名义 → Δz = 0.15·e·周期·kMorphZ
            // 超设计值 0.053 → crossfade 两态差大 = 云层呼吸感/阶段淡入淡出。
            // 钳 e·周期 ≤ 0.18 (Δz ≤ 0.06): 演化宁可慢速不跳变。
            if (p.cloudEvolve > 1e-4 && s_cycleDur > 1e-3)
                rateK = std::min(1.0, 0.18 / ((double)p.cloudEvolve * s_cycleDur));
            s_morphPhase += dtp * 0.15 * (double)p.cloudEvolve * rateK;
        }
    }
    s_morphLastT = st.timeSec;
    // #2908 方案A: 语义从 cos 相位 [0,1) 改为 3D 噪声 z 轴时间坐标 (ps_clouds
    // weatherAt z=morphLive·kMorphZ 切片连续推进, 每相位点独立新形态单向
    // 永不重复 — 根除两形态 6.7s cos 往返摆动)。wrap 改大周期 4096: ALU 噪声
    // 非周期 → 任意 wrap 都是 z 场重洗牌, 但 e=1 时 4096/0.15 ≈ 7.6h 一次且
    // 经快照 crossfade 平滑揭示 (视觉=一次云重组渐变); 上界保 morphLive
    // float32 (≤4096, 步长 2^-11) 与 z=morphLive·kMorphZ (≤12288, 五次
    // 插值量化 ~0.001) 精度安全。4096 为整数: ocean 云影 cos(2π·φ) 消费方
    // (周期 1 语义, r20.w) 在 wrap 处无缝。旧 wrap[0,1) 是 cos 周期语义遗物。
    s_morphPhase -= floor(s_morphPhase / 4096.0) * 4096.0;
    // ── pass A: 体积云 raymarch (节流: 云演化慢, 30~60Hz 足够) ──
    float cloudMaxHz = 60.0f;
    {
        static float s_envHz = -1.0f;
        if (s_envHz < 0.0f) {
            s_envHz = 60.0f;
            const char* e = fcc::envGet("FCC_SKY_CLOUD_HZ");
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
    // (#2873 风主令#14506①) 距上次云 pass 的真实间隔 — march 块预算须按时间折算:
    // 空闲渲染节流 (~1fps) 下「每调用 4ms 份额」只推进 2 块/s, 整幅重建要 30s,
    // 期间 show dome 仍是旧快照而场景光照已按遮挡压暗 → 「满云层场景黑/天空亮」。
    double cloudElapsed = 1.0 / 60.0;
    if (cloudsOn) {
        const double prevT = s_lastCloudT;
        if (prevT < 0.0 || (now - prevT) >= 1.0 / (double)cloudMaxHz) {
            cloudElapsed = (prevT < 0.0) ? 1.0 / 60.0 : (now - prevT);
            s_lastCloudT = now;
            runClouds = true;
        }
    }

    // (#3139) 平流有效风帽更新 (每帧, 早于一切消费者: trail 场更新/快照冻结/
    // march/合成): W_eff = raw·k 钳到 ≤ kAdvectOmegaCap·altitude — 角速帽随
    // 海拔自适应 (高云层允许更大世界风速, 天顶角速恒 ≤ 7°/s)
    {
        const float wr = std::hypot(st.cloudWindX, st.cloudWindZ) * kCloudAdvectK;
        const float cap = kAdvectOmegaCap * (std::max)(p.cloudAltitude, 1.0f);
        s_advectK = (wr > cap && wr > 1e-6f)
                        ? kCloudAdvectK * (cap / wr)
                        : kCloudAdvectK;
    }

    // #2663 云层轨迹交互场更新 (decay + 鼠标段 stamps; march 时刻消费)
    updateCloudTrail(xf, p, st, now);

    // (#3082) 冷启动首批顺延闸: 首块 march draw 含 PSO 创建+驱动 JIT≈29ms,
    // 与 atlas/粒子首渲染等冷启动成本同帧堆叠 → SLOW 50-60ms 前台卡顿
    // (60s轮实测 fno17 53.7ms)。首批块 draw 成功(warmed)前, 本帧墙钟已耗
    // >22ms 时顺延 march 到后续干净帧 (1/60 节流推迟一帧, cloudElapsed 按
    // 真实间隔折算块预算, 不欠产; warmed 后零开销)。
    static bool s_marchWarmed = false;
    if (!s_marchWarmed && runClouds && dx11FrameElapsedMs() > 22.0) {
        runClouds = false;
    }

    // (#3139) march段起点打点: skmarch→skcomp 段=纯 march GPU (此前 skcomp 段
    // 起点=img3d, 混入天空前段 GPU → 块价自标定高估 → 预算缩水 → 周期拉伸)
    gpuprof::mark("skmarch");
    s_diag.blocksThisFrame = 0;   // (#2865) 诊断逐帧重新累计 (周期块 + show 即时块)
    // (#2865) trailSnap 冻结场退役: march/云影/合成 override 全部直读**活场** +
    // 按各自纹理的 advection 基准时刻做风补偿 (见 marchBlock)，冻结副本无补偿
    // (显示滞后 0.6·wind·周期) 正是逆风划云硬边界与块状闪烁的来源。

    if (runClouds) {
        int sp; float steps, ls;
        qualityFor(0, sp, steps, ls);
        s_marchSteps = steps;          // (#2872) 入快照镜像 (同纹理步进同源)
        s_marchLightSteps = ls;
        if (!ensureCloudRT(g_dx11.width, g_dx11.height, sp)) {
            // RT 建失败 → 云禁用, 合成走无云
        } else {
            // #2100 dome 分块快照更新 (参考 cloud_sky.gd: 64 块轮换):
            // dome/8×8 分块 (Mid 768→96² / High 1536→192²); 参数变化 → 全刷
            // (8 块/帧 追赶); 平时 2 块/帧 = 全图 32 帧 (0.53s@60Hz) 一快照周期。
            // 周期内冻结 s_snap (time/太阳/风) → 64 块内容像素级一致
            // = 分块边界零台阶 (旧逐帧漂移 sunDir/time → 边界撕裂根因)
            // (#2908) s_domeBlock 提升文件作用域 (cloud_diag 节奏诊断消费)
            static bool s_domeFull = true;
            static float s_blockBudget = 0.0f;   // (#2281 P4) 稳态块预算跨帧累积
            static bool s_snapInit = false;
            static int s_snapIdx = 0;   // 快照序号 (抖动相位交错/crossfade去颗粒)
            static float s_lastCov = -9e9f, s_lastDen = -9e9f, s_lastDet = -9e9f;
            static float s_lastAlt = -9e9f, s_lastThk = -9e9f, s_lastEvo = -9e9f;
            static float s_lastWind[2] = {-9e9f, -9e9f};
            // (#2844/#14233) 硬编辑(用户滑条/拖太阳)标记
            static bool s_domeFast = false;
            // (#2872) dome 重建 (画质档变/首次创建) → 整周期原子复位。新纹理已
            // 清零, 而旧实现让块进度/时基续跑: 重建落在周期中途时剩下的尾部块写完
            // 即"周期完成"→ s_domeReady=true, show 只有那几块有云、其余=空 →
            // 云按 8×8 网格逐块填出且边界硬直 = 启动分块显现 (风主#14443)。
            // 复位后从块0重跑一轮 (s_domeFull=true → 8块/帧, cloudOn 门在首个
            // 完整快照前保持关闭) → 整幅一次性出现。
            if (s_domeCycleResetPending) {
                s_domeCycleResetPending = false;
                s_domeBlock = 0;
                s_domeFull = true;
                s_blockBudget = 0.0f;
                s_snapInit = false;
                s_snapIdx = 0;
                s_domeFast = false;
                s_lastCov = s_lastDen = s_lastDet = -9e9f;
                s_lastAlt = s_lastThk = s_lastEvo = -9e9f;
                s_lastWind[0] = s_lastWind[1] = -9e9f;
                s_cycleStartT = -1.0;
                s_swapT = -1.0;
                s_blendDur = 0.53;
                s_showT = -1.0;
                s_prevT = -1.0;
                s_showSnap = s_snap;
                s_prevSnap = s_snap;   // (#2908) 插值起点同步复位 (无 prev 纹理时 morphEff=show 冻结值兜底)
                s_showBakedEmpty = true;   // 新纹理尚未烘任何云
                s_prevBakedEmpty = true;
                s_domeDirtyMask = 0;
                s_domeDirtyUntilT = -1.0;
                s_lightMask = 0;   // (#2873) 新纹理未烘焙, live 光照位图一并复位
                s_trailFootNextT = -1.0;   // 位图重建立即执行
                s_trailMarchNextT = -1.0;  // 即时块刷新立即执行
                s_liveDirtyAny = false;
            }
            if (!s_snapInit) {
                // 首块前初始化快照 (进程启动后的第一周期)
                s_snapInit = true;
                snapFreezeAll(s_snap, p, st);
            }
            // #13708-1 500fps: 无云空闲锁定 — coverage≈0 且笔迹场未激活时,
            // 当前快照周期写完一轮全空 dome 后停止 march (worley 采样照走
            // = 空转 ~2ms/帧, 风主 sky.png 场景实测 = 250fps 主瓶颈)。
            // 锁定后光照漂移追赶一并屏蔽 (dome 全空, 光照无消费者); 任一
            // 恢复 (coverage>0/笔迹激活) 解锁, 参数突变检测 (下方, coverage
            // 在列) 自动全速追赶。锁定时 blocksPerFrame=0 → 零 dispatch。
            static bool s_cloudIdle = false;        // 无云空闲锁定
            static bool s_cycleSwapped = false;     // 本帧刚完成快照轮换
            // trail 场活跃 = 有可见内容 (能量镜像: stamp 注入/τ8s 衰减,
            // ε=0.01≈单划 1%) — 鼠标划过图片画云后 ~25s 内 march 正当跑
            // (云带可见衰减中), 残值消失即停 (时间戳猜测的精确化)
            const bool cloudEmptyNow =
                p.cloudCoverage <= 0.001f && s_trailEnergy <= 0.01f;
            if (cloudEmptyNow) {
                // 完成一轮轮换 = show 纹理已是全空快照 → 锁定
                if (!s_cloudIdle && s_cycleSwapped && s_domeShow >= 0)
                    s_cloudIdle = true;
            } else {
                s_cloudIdle = false;
            }
            s_cycleSwapped = false;   // 逐帧信号 (轮换处置位)
            // #2100 tod 不在参数触发列表: autoCycle 连续推进 tod, 任何阈值都会
            // 周期性触发全刷 → 周期中途重冻结 s_snap (同周期前后块不同太阳 =
            // 块接缝跳变) / 精确比较则永不轮换 (拉丝+不随昼夜)。太阳变化一律
            // 由周期轮换原子更新 (整周期单一冻结, crossfade 平滑); 用户手设编辑
            // 走下方 #2844 即刻揭示路径
            // (#2844/#14233) 用户离散编辑(tod/方位/正午高度/浊度/月相 + 云形滑条
            // = params 手设值; autoCycle 推进 State 钟不回写 params) → dome 即刻
            // 揭示: (#2908) markDomeFast 置 s_blendFastT 窗 → blend 恒 1 (在途
            // crossfade 就地走完 + 重建轮换即时呈现; 旧: blendDur=已 elapsed +
            // 轮换 fade 取下限)。否则新云形要等上一轮周期 (最长 0.9s) + 整周期
            // fade, 亮区滞后 ~1s。
            auto markDomeFast = [&]() {
                if (!s_domeReady) return;
                s_domeFast = true;
                // 在途 crossfade 就地走完 (wall-clock 分母=已 elapsed → blend 即刻到 1)
                if (s_swapT > 0.0)
                    s_blendDur = (std::max)(now - s_swapT, 1e-3);
            };
            // (#2873) 光照类编辑不再走 markDomeFast 即刻揭示: 云色/相位/强度由合成端
            // 实时重光照承担, 向光自阴影基由 show live 重 march 承担 (见下方 staleness
            // — 爆刷为单帧整幅, 故编辑不再无条件置满位图: 连续拖滑条
            // 每帧置满 = 每帧 ≈22ms GPU; 改由 staleness 阈值+间隔封顶统一驱动)。
            // (#3033) 旧 lightEdit/s_lastTod… params 逐帧基准跟踪已删 — staleness
            // 一律以「已烘焙 s_showSnap vs live」度量, 与 params 写法无关。
            if (p.cloudCoverage != s_lastCov || p.cloudDensity != s_lastDen ||
                p.cloudDetail != s_lastDet || p.cloudAltitude != s_lastAlt ||
                p.cloudThickness != s_lastThk || p.cloudEvolve != s_lastEvo ||
                st.cloudWindX != s_lastWind[0] || st.cloudWindZ != s_lastWind[1]) {
                s_lastCov = p.cloudCoverage; s_lastDen = p.cloudDensity;
                s_lastDet = p.cloudDetail; s_lastAlt = p.cloudAltitude;
                s_lastThk = p.cloudThickness; s_lastEvo = p.cloudEvolve;
                s_lastWind[0] = st.cloudWindX; s_lastWind[1] = st.cloudWindZ;
                // (#2865) 重建上升沿才冻结时基/演化相位/云形参数: 连续拖滑条时
                // 每帧重开若逐帧重冻结, 同一纹理内各块的 advection 基准与参数
                // 不一致 → 块间台阶 (症状④「块状递次更新+硬边界」根因)。上升沿
                // 冻结一次 → 64 块共用同一套参数与同一时基, 重建完成整幅揭示。
                if (!s_domeFull) snapFreezeAll(s_snap, p, st);
                s_domeFull = true; s_domeBlock = 0;
                s_shapeEditT = now;   // (#2865) 合成裁剪稳定窗基准
                markDomeFast();   // (#2844) 云形滑条突变同样即刻揭示
                // 光照类快照字段逐帧更新 (不参与 advection 时基, 无需上升沿)
                snapFreezeLight(s_snap, p, st);
            }
            // (#2873) 云光照实时化根修 (风主#14446「移动太阳位置, 对应位置云层过
            // 600ms左右才被照亮」)。旧式: 光照(含向光 od 自阴影)烘进 dome 分块快照,
            // 变更只能靠①整周期重开全速追赶 + ②快照轮换 crossfade 揭示
            // (blendDur≈周期≈0.9s, 且 rotHold 在前一轮 fade 未完时暂缓轮换) →
            // 明暗分布滞后 0.6~1.6s。现解耦:
            //   ① 合成端逐像素实时重光照 (ps_sky #2873) — 直射色/相位/环境色/雾色
            //      恒为当帧值, 零滞后 (昼夜循环的亮度/色彩变化立即跟上)
            //   ② show 纹理按「已烘焙光照 vs live 光照」超阈整幅就地重 march —
            //      marchBlock(dstIdx==show) 强制取 live 光照, 形态/时基取该纹理
            //      自己的冻结快照 → 只改明暗基、逐位其余一致, 不经轮换不经 crossfade
            //   ③ write 端仍在周期内冻结光照 (#2100 块间一致性), 轮换后若与 live
            //      差超阈立即整幅刷回 (#3033: 连续漂移下不刷, 见下)
            // ⚠️ 刷新只影响向光 od 自阴影**分布**(色/相位/强度/银边已由合成端逐像素
            //    当帧实时给出), 故阈值取柔和级别 (方向6°/dayF 0.15/色 0.15) + 刷新
            //    间隔封顶 (离散编辑 0.2s) + march GPU 时间预算份额
            //    (High ≈1块/帧, 整幅 ≈64 帧刷完) — 实测单块 High≈1.8ms, 旧「0.3ms/块」
            //    假设下昼夜循环整幅重烘可达数百块/s → autoCycle 200fps→35fps (风主#14450)。
            // (#3033 风主令#15363) 连续漂移 = 昼夜循环 / 天空拖动 (tod 持续变化)。
            // 此期间**禁止**整幅 live 重 march (#2873 爆刷): 爆刷单帧重烘 dome
            // 全部 64 块 ≈300ms GPU, 而漂移下 lightDiffers 恒真 + 快照周期
            // (cycleBase≈0.9~1.0s) → 每 ~1s 一次爆刷, dx11Present GPU 栅栏等待
            // 上一帧命令完成 → waitMax≈300ms = 「每秒停顿一次」(风主实测,
            // FenceDiag/blocksThisFrame=65 取证)。新鲜光照本就由每周期轮换把
            // live 光照冻结进新纹理并 crossfade 揭示 (#2100 单一冻结 = 零块缝),
            // 与旧爆刷的 1.0s 节拍同语义, 开销归零; 云色/相位/强度仍由合成端
            // 逐像素实时施加 (#2873①)。循环关闭/松手后本判定转 false →
            // staleness 门自动补一次爆刷收敛到 live。
            const bool driftContinuous = p.autoCycle || weather::skyDragActive(now);
            {
                const bool showStale =
                    s_domeReady && s_domeShow >= 0 && !s_cloudIdle &&
                    !driftContinuous && lightDiffers(s_showSnap, p, st);
                // 已在刷的不重置位图 (否则低位块反复刷、高位块饿死); 用户离散
                // 编辑 (拖太阳/时刻滑条) 0.2s 间隔封顶跟上 od 自阴影分布
                static double s_lightNextT = 0.0;
                if (showStale && !s_lightMask && now >= s_lightNextT) {
                    s_lightMask = ~0ull;
                    s_lightNextT = now + 0.2;
                }
            }
            // 快照周期块预算制 (#2589 时间驱动进度 + #2873 GPU 时间份额):
            // 稳态块率 = 64/周期目标 (morph 演化速率决定), 每帧不超过 march 预算
            // 剩余份额; 参数突变走 s_domeFull 追赶 (独占预算)。低档周期加长见
            // cycleBase 分支 (#2281 I7)。
            // (#2873风主令#14450) march GPU 时间预算 — 单块 march 成本按 dome 分辨率
            // 与步进数实时折算 (实测 High: dome 1536²/块 192²/主步 72 + 每步 3 向光子
            // 子步 ≈1.8ms GPU; #2804/#2281 按 ~0.3ms/块低估 6 倍 → 高速昼夜循环把
            // march 拉到数百块/s, GPU 吃满, 200fps→35fps)。每帧 march 总预算固定,
            // 三类消费者按优先级取整块: 笔迹脏块(交互即时) > live 光照重烘 > 周期块
            // (重建追赶期独占全额)。fps 降 → 预算内块数同步减少 → march GPU 占比有界,
            // 同时根除 #2804「fps降→dtF大→块多→GPU更重」下降螺旋。
            // (#2908 节奏根修 v3 — 呼吸感根治) march 预算随 evolve 扩容:
            // 快照周期收紧 (cycMax 0.16/e) 需要更高块率 — crossfade 稀释
            // (呼吸感) ∝ 相邻快照 z 差 Δz = kMorphZ·0.15·e·周期, 周期必须跟
            // 得上目标。预算 = 基价×(1+2e): e=1 → 基价×3ms/调用, 延时摄影拉满
            // 模式的合理代价 — 实际块数仍由 want 时间驱动定, 预算只放行不
            // 追加); 默认档 e≤0.05 → ~基价×1.05, 稳态 fps 不受影响。
            // (#3074 风主令: 开图 1 秒内到达并维持 150fps+) 稳态基价 4→2ms:
            // 4K 高特效稳态 GPU 实测 ≈特效本体 4.2ms+固定 ~2ms, march 4.1ms
            // 时总 ~10ms/帧 = 90fps 瓶颈 (风主实测); 降至 2.1ms → 总 ~8ms =
            // 125fps+。默认档 want 块率(64块/0.9s=1.2块/帧)×1.8ms=2.16ms 仍由
            // 预算放行 (want<预算上限), 高 e 档预算扩容保留演化能力。
            // (#3081 出图链回归修复) s_domeFull 整幅追赶期(开图首烘/参数突变
            // /dome重建)独立预算: 基价 4ms + 折算 cap 16ms (0.50.189 行为)。
            // #3074 一刀切砍半使追赶期 8块/帧→4块/帧(cap8), 64 块整幅出云
            // 时间×2 = 天空云层出现 2s→4s+ 回归(风主#3081 实测 5s)。追赶期
            // 总量有界 (64块×1.8ms≈115ms GPU) 且短暂, 不触及稳态 150fps 瓶颈;
            // 稳态(追赶结束 s_domeFull=false)维持 #3074 的 2ms/8ms 不变。
            const float kMarchBaseMs = (s_domeFull ? 4.0f : 2.0f) * (1.0f + 2.0f * p.cloudEvolve);
            float blkMs = 1.8f * ((float)s_cloudW * (float)s_cloudW / (1536.0f * 1536.0f)) *
                          ((std::max)(s_marchSteps, 8.0f) / 72.0f);
            blkMs = std::clamp(blkMs, 0.08f, 3.0f);
            // (#3082 W+T) 实测块价自标定覆盖公式兜底值 — 预算放行块数须按真实
            // GPU/块折算, 才能既满足需求率 (64块/cycTgt) 又不超帧预算
            if (s_blkCalMs > 0.0)
                blkMs = (float)(std::clamp)(s_blkCalMs, 0.05, 3.0);
            // (#2873 风主令#14506①根修/#3074) 预算按真实间隔折算 (稳态上限
            // 8ms/调用 ≈4×基价: 空闲节流 (1fps) 下仍能追赶真实时间, 整幅 64
            // 块×1.8ms≈115ms 总量, 空闲慢速烘焙无视觉影响; 追赶期上限 16ms
            // 同 0.50.189), 慢帧 (JIT/装载期) 下稳态预算膨胀减半 → "帧慢→march
            // 重→更慢"正反馈强度减半 (旧 48ms 时代的锁死螺旋已根除, 16ms 仅
            // 追赶期使用且总量有界)。
            const float marchMs = std::clamp(kMarchBaseMs * (float)std::max(1.0, cloudElapsed * 60.0),
                                             kMarchBaseMs, s_domeFull ? 16.0f : 8.0f);
            const int marchBudget = (std::max)(1, (int)floorf(marchMs / blkMs));
            const bool lightPend = s_lightMask != 0;
            const bool dirtPend = s_domeDirtyMask != 0 &&
                                  (s_lastStampN > 0 || now >= s_trailMarchNextT);
            int nTrailShare = dirtPend ? (std::min)(marchBudget, (marchBudget + 1) / 2) : 0;
            int nLightShare = lightPend ? (std::min)(marchBudget - nTrailShare,
                                                     (marchBudget - nTrailShare + 1) / 2) : 0;
            if (nLightShare < 1 && lightPend && marchBudget - nTrailShare >= 1)
                nLightShare = 1;
            int blocksPerFrame;
            double cycTgt = 0.9;   // #2804 周期目标 (else 分支计算; 轮换 gate 消费)
            if (s_cloudIdle) {
                // #13708-1 500fps: 无云空闲 — 零 march 零轮换 (dome 已全空)
                blocksPerFrame = 0;
            } else if (s_domeFull) {
                // 重建追赶: 独占本次 march 预算 (show 未就绪, 笔迹/光照重烘无意义)。
                // 上限 32 块 (#2873: 旧 8 — 空闲节流下整幅重建需数十次调用)。
                blocksPerFrame = (std::min)(32, marchBudget);
                nTrailShare = 0;
                nLightShare = 0;
                s_blockBudget = 0.0f;   // 追赶结束后从满预算重启稳态
                s_cycleStartT = -1.0;   // #2589 稳态周期基准重置(下窗重建)
            } else {
                // #2589 快轮换分块模式(默认0.15s周期=7.1块/帧≈3.1ms GPU,
                // 4K高性能预算内): 全图实测skcomp=28ms超预算(风主实测帧率
                // 暴跌)→回退分块; 但0.15s轮换+新低速(evolve≤1,系数0.025)
                // 下步进=0.24px/周期不可见, 15Hz步进在视觉暂落下=连续;
                // FCC_SKY_CLOUD_CYCLE=0.002可切全图实时(低分辨率/强GPU);
                // Low档0.8s分块(march预算减半)
                static double s_envCycle = -1.0;
                if (s_envCycle < 0.0) {
                    const char* e = fcc::envGet("FCC_SKY_CLOUD_CYCLE");
                    s_envCycle = (e && e[0]) ? atof(e) : -2.0;
                }
                // #2663 云轨迹交互激活时快照周期收紧 (0.15→0.09s): 航迹效果
                // 传播到 dome 的延迟减半 (march块率≈×1.7, 仅交互激活期间;
                // 风主令#12560 响应不平滑/太慢对症)
                // (#2873风主令#14450) 周期只按 morph 演化速率定, 不再随光源角速度收紧。
                // 旧 #2795「光源角速度自适应周期」把 autoCycle/拖 tod 时的周期压到
                // 0.15s (滞后≤2°) — 但该滞后语义是为「光照烘进快照」设计的; #2873 已把
                // 云的明暗基/色彩/相位/银边移到合成端逐像素实时施加, 快照周期与光照
                // 滞后无关。实测单块 march ≈1.8ms GPU (High), 周期率与预算的交互见
                // kMarchBudgetMs 处 (#2908 预算随 evolve 扩容后周期可收紧)。
                // (#2908 节奏根修 v3) 周期上限 = 0.16/evolve (旧 0.24): 快照跨度
                // Δz = kMorphZ·0.15·e·周期 → 0.16/e 下 Δz ≈ 0.053 **全档自归一**
                // (e≥0.18; e<0.18 落 0.9s 封顶, Δz 更小) — crossfade 稀释(呼吸感)
                // 与滑条位置无关恒不可辨; 旧 0.24/e 在预算拉伸周期 (High e=1 实际
                // 0.39s ≫ 名义 0.24s) 下 Δz=0.176 → 两场 lerp 中间态显著稀释 =
                // 「云层忽浓忽淡呼吸感/节奏反复」根因 (风主三次实测)。低档预算
                // 减半 → 周期下限同比例放宽由预算钳制自然承担 (块率不足时周期
                // 拉长, v2 分母 regime-aware 令揭示率恒等于实际烘焙节拍)。
                double cycleBase;
                if (aq::effectiveMode() == (int)aq::Mode::Low) {
                    cycleBase = 0.8;
                } else if (s_envCycle > 0.0) {
                    cycleBase = s_envCycle;   // 显式 env 覆盖
                } else {
                    double cycMax = 0.16 / (std::max)(p.cloudEvolve, 0.05f);
                    // (#3139) 周期随平流误差自适应收紧: 快照对重投影体积误差 =
                    // W·周期·(层厚比例) — 大风速下须缩短周期把每步平移压回
                    // 不可辨量级 (15m 目标), 低风/静止场景保持 0.9s 节奏 (零
                    // 额外烘焙成本)。e 决定的上限 (morph Δz 自归一) 与风驱下限
                    // 取小; 揭示速率=Δz/周期 与周期无关, 收紧不改变演化语义。
                    const float wEff = std::hypot(st.cloudWindX, st.cloudWindZ) * s_advectK;
                    const double errCycle = 15.0 /
                        (std::max)((double)wEff * (0.5f * p.cloudThickness /
                                    (std::max)(p.cloudAltitude + 0.5f * p.cloudThickness, 1.0f)), 0.05);
                    cycleBase = (std::min)((std::min)(cycMax, 0.9),
                                           (std::max)(errCycle, 0.15));
                }
                // (#2804/#13987风主令: 云交互"1秒演化加速"根除) 交互激活不再
                // 缩短快照周期 — 周期率的任何变化都改变 crossfade 揭示速率
                // (旧 trailFast 0.9→0.35s: 轮换后首个 crossfade 呈现 0.9s
                // 演化量跨 0.45s ≈×2 加速 ~1s, 且周期中途轮换 = crossfade
                // 中途重启跳变; 0.09s 版 ×10)。笔迹即时性改由「脏区 live 直
                // 写 show 纹理 + 合成端 blend override」承担 (见下方), 周期
                // 率恒定 = 演化速率恒定, 交互期帧率≈基线 (cap=3 常态)。
                cycTgt = cycleBase;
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
                int want = (int)ceil(el / cycTgt * 64.0);
                // (#2873风主令#14450) 周期块上限 = 本帧 march 预算剩余份额。
                // 旧 cap=clamp(⌈64·dt/周期⌉,3,8) 以「0.3ms/块」假设给帧预算
                // ≤2.4ms, 实测单块 High≈1.8ms → 8块/帧=14ms GPU, 高帧率需求下
                // march 直接吃掉大半帧时间。落后超过半幅时临时放宽到 2× 份额
                // 追赶 (仍受绝对上界 8), 防 #2589 周期超时自愈反复重置。
                {
                    int cap = (std::max)(marchBudget - nTrailShare - nLightShare, 1);
                    // (#2873 风主令#14506①) 加倍追赶上限随本次时间折算预算 (旧硬钳 8:
                    // 低帧率下 want 增长远快于进度 → 周期永不完成, 云长期停留在旧快照)
                    if (want - s_domeBlock > 32) cap = std::min(std::max(cap * 2, 4), 32);
                    blocksPerFrame = std::clamp(want - s_domeBlock, 0, cap);
                }
            }
            const int kBlk = s_cloudW / 8;   // dome/8 (低档768→96, #2281 I7)
            // (#2908 v4) rotHold 轮换显示门移除: 轮换只等烘焙 (64 块完成),
            // 不等 blend — Δz≈0.053 下 blend 中途截断跳变不可见 (旧门防的是
            // A/B 大差场的重开跳变, 该约束随 Δz 收紧失效; v2 重引入的门在滑
            // 条瞬变时旧长分母扣住轮换 = 冻结-反弹振荡, 风主实测「节奏反复」)。
            // 轮换后新 blend 从 prev(=老 show) 起点连续, 截断残差 ≤ (1−f)·Δz。
            // (#2865) 单块 march 通用路径 (周期块 / show 上笔迹命中块共用):
            // snap = 该纹理的**唯一**参数与时基域; bakeBaseT = 该纹理的 advection
            // 基准时刻 (周期块=s_snap.t 轮换后成为其 s_showT; show 直写块=s_showT)。
            // trail 一律采**活场**, 采样偏移 = kCloudAdvectK·wind·(bake时刻−基准) —
            // 与合成端 cloudWind2·ageShow 同标度同基准代数相消 → 材质显示位置恒等于
            // 其当前场位置 (旧: 周期块 off=0 靠冻结快照承载, 滞后 0.6·wind·周期;
            // live 直写带 off → 两者在窗口边界错位 = 逆风划云头部硬边界)。
            auto marchBlock = [&](int px, int py, int pw, int ph,
                                  const DomeSnap& snap, int dstIdx,
                                  double bakeBaseT, bool liveLight = false) {
                CBClouds cb = {};
                // dome 方向空间 — 屏幕/图片映射字段不适用 (保留兼容占位)
                cb.horizonV = snap.horizonV;
                cb.fovV = p.fovVRad();   // #2412 相机视角滑条(全链同源)
                cb.aspect = 1.5f;
                cb.time = (float)snap.t;
                // (#2865) 云形参数全部取自快照 (旧直读实时滑条 → 同一纹理块间
                // 混装新旧参数 = 拖覆盖率时块状递次硬边界, 风主#14335④)
                cb.cloudBase = snap.altitude;
                cb.cloudThick = snap.thickness;
                cb.coverage = snap.coverage;
                cb.density = snap.density;
                cb.detailAmp = snap.detailAmp;   // (#2316令1) 画质档折减已冻结在快照
                // (#2872) 快照同源 (旧直读当帧画质档); (#2889) 视步数不降 —
                // 旧版爆刷 nSteps 216→76 使重烘的云 alpha/轮廓欠采样坍缩变薄
                // (视路 span∝云厚 → 厚云淡出更多, 风主#14608「移动太阳时云层
                // 大部分淡出」根因) — 视步数与该纹理满质烘焙一致 (同 dt/同抖动
                // hash/同步进序列) → 形态三通道逐位不变, 移动太阳只改明暗。
                cb.steps = snap.steps;
                cb.windX = snap.windX * snap.advectK;   // #2100 ×10→×0.6 (#9656两轮:
                cb.windZ = snap.windZ * snap.advectK;   // ×10=260m/s 演化太快→×0.3
                                                 // 相对当前 = 15.6m/s (风主令 06:50);
                                                 // 与场平流/显示 advection 同源常量;
                                                 // (#2872) 取快照风 — 实时风会让周期
                                                 // 内先后烘焙的块形态域错位 = 块硬边界
                // (#2900) 向光 od 采样步数**恒为 2** — 满质与爆刷共用同一采样集
                // (d0,d1,dFar) + 同一 rhoAvg 公式 → 逐位数值一致。旧式满质按
                // 画质档 3/5/6 步: 锥形扩散第 3+ 步横向偏移数百 m 在碎积云区
                // 系统性采出云柱 (d3≈0) → rhoAvg=(d0+d1)/3 vs 爆刷 (d0+d1)/2,
                // od 差 ~33% → 停止拖太阳后 crossfade 揭示满质版 = 云层整幅变
                // 亮 (风主#14739: 阴影暗部逐渐变亮, 立体感远不如爆刷版)。
                // od 为柔和低频项 (#2873), 2 步标定 = 风主验收的观感。
                cb.lightSteps = 2.0f;
                cb.noiseScale = 1.0f / 900.0f;
                cb.evolve = snap.evolve;
                cb.flashI = snap.flash;
                // 闪点: 快照时的图片UV → dome oct uv (CPU 换算)
                {
                    float iu = snap.flashX, iv = snap.flashY;
                    float fv = p.fovVRad();   // #2412 相机视角(同CB)
                    float asp = xf.dw / (std::max)(xf.dh, 1e-4f);
                    float fovH = 2.0f * atanf(tanf(fv * 0.5f) * (std::max)(asp, 1e-4f));
                    float yaw = (iu - 0.5f) * fovH;
                    float pitch = (snap.horizonV - iv) * fv;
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
                memcpy(cb.sunDir, snap.sunDir, sizeof(cb.sunDir));
                cb.dayF = snap.dayF;
                memcpy(cb.moonDir, snap.moonDir, sizeof(cb.moonDir));
                cb.moonI = snap.moonI;
                memcpy(cb.sunColor, snap.sunColor, sizeof(cb.sunColor));
                cb.turbidity = snap.turbidity;
                memcpy(cb.moonColor, snap.moonColor, sizeof(cb.moonColor));
                // (#2873) live 光照由调用方显式声明 (liveLight): 仅整幅原子爆刷
                // 允许 — 全 64 块同帧同 live 光照 → 块间零差。写 show 的部分块
                // (笔迹脏块) 一律取 snap (=s_showSnap) 光照: 与该纹理其余块
                // (轮换 s_snap 冻结烘) 同一基 — 旧 dstIdx==show 隐式强制 live,
                // 拖太阳时 (云鼠标笔刷滑条开着, 光标轨迹持续 stamp) 脏块用当帧
                // 太阳、周围块用冻结太阳 → od 基块间跳变 = dome 块边界断层
                // (风主 #15900); 形态/时基仍取该纹理冻结快照不变。
                if (liveLight) {
                    memcpy(cb.sunDir, st.sunDir, sizeof(cb.sunDir));
                    memcpy(cb.moonDir, st.moonDir, sizeof(cb.moonDir));
                    cb.dayF = st.dayF;
                    cb.moonI = st.moonI;
                    memcpy(cb.sunColor, st.sunColor, sizeof(cb.sunColor));
                    memcpy(cb.moonColor, st.moonColor, sizeof(cb.moonColor));
                    cb.turbidity = p.turbidity;
                }
                // #2100 26→36: 可见地平带云在5-30km, 旧26使10-20km云雾化
                // 42-46%=奶白感; 36让主体带保留对比, ≤3.5°仍全程雾化掩
                // 盖 farKm=40 裁剪孔 (40km处 fade≈1.11 饱和同旧端点)
                cb.distFadeKm = 36.0f;
                cb.screenSize[0] = (float)g_dx11.width;
                cb.screenSize[1] = (float)g_dx11.height;
                cb.frameId = (float)(s_frameId % 1024);
                cb.farKm = 40.0f;
                cb.blockX = (float)px;   // r11.xy=视口原点(像素, shader 已不消费; 保留布局)
                cb.blockY = (float)py;
                cb.domeSize = (float)s_cloudW;   // #2100 dome (ps_clouds duv=dome像素/domeSize; I7低档768)
                cb.morphLive = (float)snap.morph;   // (#2865) 与结构域 time 同一冻结时基:
                // 旧取实时 s_morphPhase → 同一纹理内各块/直写块按各自 bake 时刻取值,
                // 相邻块形态重组相位不同 = 演化大时块状来回闪烁+硬边界 (风主#14335③);
                // 连续性由合成端 crossfade (prev/show 两相位) 承担, 与 #2589 观感一致。
                // (#2908 方案A) 相位=3D噪声 z 轴坐标 (weatherAt z 切片连续推进):
                // 快照冻结令周期块/笔迹脏块/live光照重march 全部同相位 → 笔迹材质
                // (经 wb/grad 天气图) 与周围天然云逐位一致 — trail 对齐审计结论:
                // morph 相位与 trailOffX/Y 风advection时基正交, 冻结快照已消除
                // bake 时刻相位差, 无需额外补偿 (对齐 trailOffX/Y 同式时基差值模式)。
                // t8=轨迹交互场 (#2865): 一律读**活场** (周期块与即时块同源), 采样
                // 偏移按本纹理 advection 基准补偿 → 显示位置 = 材质当前场位置。
                // #2795: 场能量镜像≈0(从未划线/已排空)时不绑 SRV 且 brushOn=0 —
                // march 每步 cloudShape 的 brush 分支整段跳过 (#2851 采样+剔除+竖向窗)
                const bool trailLive = s_trailOn && s_trailEnergy > 0.01f;
                ID3D11ShaderResourceView* trailSrv =
                    trailLive ? s_trail[s_trailCur].srv : nullptr;
                // (#2870) 生成链: 生成场(t8)+半径记录场(t9) — 78aed96 消费链;
                // 驱散场挪 t10 (9dc0 消费链), 绑定数组 9→11
                ID3D11ShaderResourceView* trailGenSrv =
                    trailLive ? s_trailGen[s_trailGenCur].srv : nullptr;
                ID3D11ShaderResourceView* trailRadSrv =
                    trailLive ? s_trailRad[s_trailGenCur].srv : nullptr;
                const double offAge = (std::max)(0.0, st.timeSec - bakeBaseT);
                cb.trailOffX = st.cloudWindX * s_advectK * (float)offAge;  // r11.w
                cb.trailOffY = st.cloudWindZ * s_advectK * (float)offAge;  // r12.w
                cb.trailGenOff[0] = st.cloudWindX * s_advectK * (float)offAge;
                cb.trailGenOff[1] = st.cloudWindZ * s_advectK * (float)offAge;
                cb.trailGenOff[2] = s_trailTanD;   // r14.z (#2873⑦) 生成笔刷角半径 tanδ
                cb.brushOn = (trailSrv || trailGenSrv) ? 1.0f : 0.0f;  // #2663 云轨迹交互
                cb.brushK = trailRodDev(p);  // r12.z (#2851: 只供诊断回读, march
                                             // 竖向窗自行按同式 skTrailDev 计算)
                // (#13762) 域剔除 AABB: 有效域外 trail 场恒 0 → march brush 分支
                // 可整段跳过 (数学等价)。AABB 空 (能量残窗但从未 stamp) = 填
                // 全域 (保护性, 不剔除)。
                // (#2865) 剔除域 = 场域 **平移 −off** (shader 采样坐标 = cRay+off
                // 须落在场域内): 旧直接用场域, |off|>512m 余量时边缘材质被硬比较
                // 剔掉 = 大风速划云的矩形硬边之一。
                if (trailSrv && s_trailAabbMin[0] <= s_trailAabbMax[0]) {
                    const float ax0 = s_trailAabbMin[0] - cb.trailOffX;
                    const float ax1 = s_trailAabbMax[0] - cb.trailOffX;
                    const float az0 = s_trailAabbMin[1] - cb.trailOffY;
                    const float az1 = s_trailAabbMax[1] - cb.trailOffY;
                    cb.trailAabb[0] = (std::min)(ax0, ax1);
                    cb.trailAabb[1] = (std::max)(ax0, ax1);
                    cb.trailAabb[2] = (std::min)(az0, az1);
                    cb.trailAabb[3] = (std::max)(az0, az1);
                } else {
                    cb.trailAabb[0] = cb.trailAabb[2] = -40960.0f;
                    cb.trailAabb[1] = cb.trailAabb[3] = 40960.0f;
                }
                // (#2870) 生成场 AABB (世界XZ 域, 剔除同式)
                if (trailGenSrv && s_trailGenAabbMin[0] <= s_trailGenAabbMax[0]) {
                    const float gx0 = s_trailGenAabbMin[0] - cb.trailGenOff[0];
                    const float gx1 = s_trailGenAabbMax[0] - cb.trailGenOff[0];
                    const float gz0 = s_trailGenAabbMin[1] - cb.trailGenOff[1];
                    const float gz1 = s_trailGenAabbMax[1] - cb.trailGenOff[1];
                    cb.trailGenAabb[0] = (std::min)(gx0, gx1);
                    cb.trailGenAabb[1] = (std::max)(gx0, gx1);
                    cb.trailGenAabb[2] = (std::min)(gz0, gz1);
                    cb.trailGenAabb[3] = (std::max)(gz0, gz1);
                } else {
                    cb.trailGenAabb[0] = cb.trailGenAabb[2] = -40960.0f;
                    cb.trailGenAabb[1] = cb.trailGenAabb[3] = 40960.0f;
                }
                // (#3082 W) 天气场: 按本块 CB 同源烘焙 (同签名=本周期已烘, 直接复用)
                bakeWeatherIfNeeded(cb);
                cb.weatherQ = s_weatherValid ? cb.farKm * 1000.0f / 6000.0f : 0.0f;
                ID3D11ShaderResourceView* wsrv = dx11worley::srvCloud();
                ID3D11ShaderResourceView* srvs[12] = { nullptr, wsrv, nullptr, nullptr,
                                                       nullptr, nullptr, nullptr,
                                                       s_noise3DSrv,
                                                       trailGenSrv, trailRadSrv,
                                                       trailSrv,
                                                       s_weatherValid ? s_weatherSrv
                                                                     : nullptr };
                // t7=噪声3D t8/t9=生成链 t10=驱散场 t11=天气场 (#3082 W)
                if (ID3D11SamplerState* ws = dx11worley::wrapSamp())
                    g_dx11.context->PSSetSamplers(2, 1, &ws);
                if (s_samp3D)
                    g_dx11.context->PSSetSamplers(3, 1, &s_samp3D);   // s3=3D trilinear (#2100)
                drawQuadSub(s_dome[dstIdx].rtv, px, py, pw, ph, s_psClouds,
                            srvs,
                            (s_noise3DSrv || trailSrv || s_weatherValid) ? 12 : (wsrv ? 2 : 0),
                            s_cbClouds, &cb, sizeof(cb));
                s_diag.blocksThisFrame++;   // (#2865) 诊断: 本帧 march 块数
                s_marchWarmed = true;       // (#3082) 首批draw已过PSO/JIT, 闸退役
            };
            // (#3139十轮) hEff 读回泵: 轮换入队的 mip 读回延迟 3 帧到期后
            // Map+下传 (Map 在轮换帧同步执行会等 GPU 队列 = 4Hz hitch)
            pumpHEffField();
            // (#2863) 噪声烘焙竞态 gate: warmUp 放行 (ensureCloudRT 完成即
            // s_warmPending=false) 早于后台 bakeCloudNoise 完成 (~1.2s) — 期间
            // march 读 null t7 采样=0, 块内容塌成"无云块"仍照常推进+轮换;
            // 烘焙完成落在周期中途时首/次快照=无云块+有云块混合, crossfade
            // 渐现"部分块有云" = 启动分块显现。gate: 噪声就绪前不 march 不
            // 推进块 — cloudOn 门 (首快照完成前不合成) 保证整幅出现, 且
            // 烘焙完成后 8 块/帧 0.13s 即出云 (旧路径需等下下周期 ~2.9s)。
            for (int b = 0; s_noise3DSrv && b < blocksPerFrame; b++) {
                if (s_domeBlock >= 64) {
                    // (#2908 v4/#3139) 轮换不等 blend: gate 实测致周期锁死在
                    // 旧 blendDur 上 (cycleDur 1.1s > cycTgt 0.9, 每轮再等 stale
                    // blend = 忽快忽慢加重), Δz 钳制下截断残差不可见 → 移除
                    // (#2908 v4) 快照周期完成: 轮换 write→show→prev, 记录周期时长
                    s_diag.swapBlock = s_domeBlock;   // (#3139) 取证: 轮换时块进度
                    s_diag.gateHold = 0;
                    s_domeBlock = 0;
                    s_domeFull = false;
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
                    // (#3088) 首幅云层就绪打点 (天空视觉出现时刻, 验收口径取证)
                    static bool s_readyLogged = false;
                    if (!s_readyLogged) {
                        s_readyLogged = true;
                        dbgPrint("[sky] domeReady 首幅云层就绪 +%.0fms\n",
                                 (platformGetTime() - g_fccBootT0) * 1000.0);
                    }
                    s_snapIdx++;
                    s_cycleSwapped = true;   // #13708-1 无云空闲锁定信号
                    // (#3139十轮) 轮换帧更新低频 hEff 场 (mip0 完整瞬间;
                    // 新 show 域 + 新 s_showSnap 参数 → 合成端 t20 本帧生效)
                    updateHEffField();
                    // 快照capture时刻轮换 (advection 输入; 先记旧值再更新)
                    s_prevT = s_showT;
                    s_showT = s_snap.t;
                    double nowSwp = platformGetTime();
                    // (#2908 节奏根修 v4) crossfade 分母 = **本轮实测周期** (先更
                    // 新 s_cycleDur 再取值 — v2 用上轮值+rotHold 反馈环在滑条
                    // 瞬变时振荡: 旧长分母扣住轮换=冻结段, 再反弹=忽快忽慢):
                    // 轮换不再等待 blend (rotHold 移除) — Δz≈0.053 下 blend 中途
                    // 截断的跳变 ≤ 残差×Δz 不可见 (旧 rotHold 防的是 A/B 大差场
                    // 的重开跳变, 该约束随 Δz 收紧失效); 分母纯实测 = 任意预算
                    // 档揭示率恒等于真实烘焙节拍, 无锁死 (轮换永不等待 blend,
                    // 周期缩短方向一帧内收敛)。硬编辑轮换 fade 取下限 0.05 即
                    // 刻呈现; 追赶期不回写 s_cycleDur (稳态节奏基准防污染保留)。
                    if (s_swapT > 0.0 && nowSwp - s_swapT > 1e-3)
                        s_cycleDur = nowSwp - s_swapT;
                    if (s_domeFast) {
                        s_blendDur = 0.05;
                        s_domeFast = false;
                    } else {
                        s_blendDur = std::clamp(s_cycleDur, 0.05, 2.5);
                    }
                    s_swapT = nowSwp;
                    s_cycleStartT = nowSwp;   // 新周期时间基准
                    // (#2804/#13987) show 纹理参数快照: 刚完成 write 所用的全
                    // 部冻结参数 — show 上的即时重 march 用它确定性复现 ambient
                    // (同参数同输入=逐位一致, 只更新 trail 贡献 = 零跳变);
                    // (#2908) 旧值先滚入 s_prevSnap (云影 morphEff 插值起点)
                    s_prevSnap = s_showSnap;
                    s_showSnap = s_snap;
                    // (#2873) 本周期冻结光照与 live 差超阈 → 新 show 立即整幅刷回
                    // live (形态不变, 只改向光自阴影基)。#3033: 连续漂移下不刷 —
                    // 本纹理刚按周期起始冻结的 live 光照烘出, 再整幅重烘只抹平
                    // ≤1 周期的漂移差, 代价是单帧 64 块 ≈300ms GPU (每周期一次
                    // = 「每秒停顿一次」); 离散编辑时 driftContinuous=false,
                    // 由 staleness 门照常刷回
                    if (!driftContinuous && s_domeReady && !s_cloudIdle &&
                        lightDiffers(s_showSnap, p, st))
                        s_lightMask = ~0ull;
                    // (#2865) 「烘焙为空」内容镜像随 3 纹理环滚动 (裁剪/门控依据,
                    // 不再用实时滑条阈值)
                    s_prevBakedEmpty = s_showBakedEmpty;
                    s_showBakedEmpty = (s_showSnap.coverage <= kCloudBakedEmptyCov);
                    // (#2872) 新 show 的 advection 基准已变 (s_showT=新周期 t),
                    // 笔迹材质在 dome 中的显示位置随 baseT 改变 → 位图与块刷新立即
                    // 重建/执行 (否则新 show 里笔迹按旧 baseT 烘焙 = 错位)
                    s_trailFootNextT = -1.0;
                    s_trailMarchNextT = -1.0;
                    // 新周期快照: 冻结当前 time/相位/太阳/云形 (内容跨块一致性的根)
                    snapFreezeAll(s_snap, p, st);
                }
                marchBlock((s_domeBlock % 8) * kBlk, (s_domeBlock / 8) * kBlk,
                           kBlk, kBlk, s_snap, s_domeWrite, s_snap.t);
                s_domeBlock++;
            }
            // ── (#2865/#2872) 笔迹所在块每帧重 march ──
            // 脏块位图由 trailFootDirtBuild 每帧按材质在 dome 中的当前位置重建
            // (baseT=s_showT 帧风补偿, 与 march 采样逐位同口径), 命中块用 **show
            // 自己的** s_showSnap 参数 + baseT 基准风补偿重 march → ambient 与周围
            // 逐位一致、trail 位置与周期块同源 (#2804/#14288「当帧可见」语义保留)。
            // (#2872) 两处根修:
            //   ① 去 s_domeDoneMask 一次性锁存 — 旧命中块只刷一次, 之后该块笔迹
            //      幅/年龄冻结而相邻块在各自时刻烘焙 → show 内笔迹浓淡按块跳变 =
            //      直线块边界 (风主#14445「块边界没对齐、更新不及时」); 现在笔迹
            //      所在块同帧全部刷新到同一材质状态 → 零块边界。
            //   ② 每帧上限按 dome 尺寸折算 (块 march 成本∝块像素, High 1536²
            //      ≈0.3ms/块): 未刷完时本轮不启用合成端 blend 强制 — 笔迹延迟一帧
            //      经 crossfade 淡入, 避免"部分块新/部分块旧"被 override 读成硬边。
            // 有新 stamp (描绘中) 逐帧刷新 = 笔迹当帧全块一致; 无 stamp 的衰减/
            // 漂移尾程按 0.1s 节流整批刷新 (一批内所有块同帧更新, 块间差异≤一次
            // 节流量的消散 ≈不可辨) — 尾程长期占用的 march 预算得以回收。
            const bool dirtRefresh = s_lastStampN > 0 || now >= s_trailMarchNextT;
            trailFootDirtBuild(now, st.cloudWindX, st.cloudWindZ,
                               s_lastStampN > 0);
            if (dirtRefresh) s_trailMarchNextT = now + 0.1;
            if (now > s_domeDirtyUntilT) s_domeDirtyMask = 0;
            uint64_t pend = s_domeDirtyMask;
            if (pend && dirtRefresh && s_noise3DSrv && s_domeShow >= 0 &&
                s_domeReady) {
                const double baseT = (s_showT > 0 ? s_showT : st.timeSec);
                // (#2873#14450) 上限改为 march 预算份额; 描绘中(有新 stamp)可临时
                // 超支到 2× 预算 (≤8块) — 交互即时性优先, 超支只发生在描绘帧。
                // (#3128) 描绘期刷完**全部**脏块 — 旧上限 8 块: 长笔迹命中块数可 >8,
                // pending 块保留旧 baked (无笔迹内容) → 生成云沿屏幕空间块状断续、
                // 且 pend!=0 使合成端 blend override 不启用 (风主令#15860 根因)。
                // 封顶 32 块防整幅爆刷; 非描绘期仍按 march 预算份额 nTrailShare。
                const int capTrail = s_lastStampN > 0
                    ? (std::min)(32, maskPop(pend))
                    : nTrailShare;
                int n = 0;
                while (pend && n < capTrail) {
                    int b = 0;
                    while (!(pend & (1ull << b))) b++;
                    pend &= ~(1ull << b);
                    // 光照基 = s_showSnap (与 show 其余块同源, 见 marchBlock 注释)
                    marchBlock((b % 8) * kBlk, (b / 8) * kBlk, kBlk, kBlk,
                               s_showSnap, s_domeShow, baseT);
                    n++;
                }
                // 写 show.rtv 后合成端要绑 show.srv: 同帧 RTV→SRV 必解绑
                ID3D11RenderTargetView* nullRtv = nullptr;
                g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
            }
            s_liveDirtyAny = s_domeReady && s_trailOn &&
                             s_trailEnergy > 0.01f && s_domeDirtyMask != 0 &&
                             pend == 0;   // (#2872) 脏块全刷完才强制 blend=1

            // ── (#2873) show live 光照重 march ──
            // (#2873 风主令#14446①) **单帧整幅爆刷**: mask 一帧内全部重
            // march → 全图同一时刻换到 live 光照基, 块间零差异。旧份额制
            // (High ≈1块/帧, 64 帧刷完 ≈1.8s) 使刷新期相邻块明暗基不同步
            // ΔL≈25 → 「自左至右块状递次更新带硬边界」(实测 blk.py t=0.5s 格差
            // 15~25)。od 采样集与周期块同源 (lightSteps 恒 2, #2900) →
            // 云形态/可见性逐位不变 (#2889); 单块 GPU ≈0.9ms,
            // 整幅 ≈59ms; 调用侧间隔封顶 (手设 0.2s / 循环 1.0s) → 拖动期摊薄后
            // 平均帧率与旧版同量级, #14450 基线不回退。
            if (s_lightMask && s_noise3DSrv && s_domeShow >= 0 && s_domeReady &&
                !s_cloudIdle) {
                const double baseT = (s_showT > 0 ? s_showT : st.timeSec);
                while (s_lightMask) {
                    int b = 0;
                    while (!(s_lightMask & (1ull << b))) b++;
                    s_lightMask &= ~(1ull << b);
                    marchBlock((b % 8) * kBlk, (b / 8) * kBlk, kBlk, kBlk,
                               s_showSnap, s_domeShow, baseT,
                               true);   // 整幅原子爆刷 = 唯一合法 live 光照入口
                }
                snapFreezeLight(s_showSnap, p, st);
                ID3D11RenderTargetView* nullRtv = nullptr;   // RTV→SRV 同帧解绑
                g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
            } else if (s_lightMask) {
                s_lightMask = 0;   // 无消费者 (空闲锁定/噪声未就绪) → 丢弃
            }
            // (#2865) 诊断镜像 (作用域内 statics 无法在合成段读取)
            s_diag.domeBlock = s_domeBlock;
            s_diag.domeFull = s_domeFull;
            s_diag.dirtyPop = maskPop(s_domeDirtyMask);
            s_diag.donePop = maskPop(s_lightMask);   // (#2873) 复用为 live 光照待刷块数
            // (#3139) 预算/节奏镜像 (判定块率塌缩与 gate 行为)
            s_diag.marchBudget = marchBudget;
            s_diag.blocksPerFrame = blocksPerFrame;
            s_diag.cycTgt = (float)cycTgt;
        }
    }

    // (#2316/#3139) GPU计时细分: skmarch(前)→skcomp(此) = 纯 march GPU,
    // 此后=合成pass (skcomp段起点改由skmarch锚定, 不再混入天空前段)
    gpuprof::mark("skcomp");
    s_diag.blkCalMs = (float)s_blkCalMs;   // (#3139) 取证: 自标定块价
    // (#3082 W+T) 单块 march 真实 GPU 价自标定 — skcomp 段 (≈march GPU/帧均值,
    // GPU timestamp 3s 窗) × 本窗 sky::frame 调用数 = 本窗 march GPU 总量, ÷ 本窗
    // 块数 = 真实块价。预算折算须跟随实测: W/T 前 ~1.8-2.3ms/块, 后 ~0.7ms/块,
    // 常量失配会欠产把轮换周期拉离设计值 (#2908 节奏语义) 或过产螺旋。
    {
        static double calT = -1e9;
        static long long calBlocks = 0, calFrames = 0;
        // (#3139) 累计口径=gpuprof 实际测量帧 (每4帧采1次): avgMs 是采样帧均值,
        // 若按全帧累计块数, march 稀疏时 "采样帧GPU均值 ÷ 全帧块均值" 高估块价
        // ~4× → 预算缩水螺旋 (症状: 块率塌缩/周期拉爆/淡入淡出加重)
        if (gpuprof::measuredThisFrame()) {
            calBlocks += s_diag.blocksThisFrame;
            calFrames++;
        }
        if (now - calT >= 3.0) {
            std::vector<std::string> lbl;
            std::vector<double> avgMs;
            double tot = -1.0;
            int wn = 0;
            gpuprof::getLastWindowSnapshot(lbl, avgMs, tot, wn);
            for (size_t i = 0; i < lbl.size(); i++) {
                if (lbl[i] == "skcomp" && calBlocks > 0 && calFrames > 0) {
                    double v = avgMs[i] * (double)calFrames / (double)calBlocks;
                    if (v > 0.02 && v < 8.0) s_blkCalMs = v;
                }
            }
            calT = now;
            calBlocks = 0;
            calFrames = 0;
        }
    }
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
    cb.sunDiskSize = p.sunDiskSize;   // #2762 滚轮悬停缩放 (默认1.35; shader
                                      // 逐像素解析天然支持变尺寸, #2335)
    memcpy(cb.moonDir, st.moonDir, sizeof(cb.moonDir));
    cb.moonI = st.moonI;
    memcpy(cb.sunColor, st.sunColor, sizeof(cb.sunColor));
    cb.turbidity = p.turbidity;
    memcpy(cb.moonColor, st.moonColor, sizeof(cb.moonColor));
    cb.moonPhase = p.moonPhase;
    cb.starInt = p.starIntensity;
    cb.fogDensity = p.fogDensity;
    cb.dayF = st.dayF;
    // (#2865) 合成门控建立在 **baked 内容镜像**上 (s_showBakedEmpty 随 3 纹理环
    // 滚动): show 实际烘过云 → 照常合成, 残云经 crossfade 自然淡出。旧用实时滑条
    // cov>0.003 一刀切, 覆盖率下调瞬间把仍含云的 show 整段跳过 = 云层整体消失
    // (风主#14335①)。空镜像 + 无笔迹 = 零 dome 采样 (500fps 语义不变)。
    cb.cloudOn = (s_domeReady && s_domeShow >= 0 && s_dome[s_domeShow].srv &&
                  (!s_showBakedEmpty || s_trailOn || s_liveDirtyAny)) ? 1.0f : 0.0f;
    // (#2873) 云重光照常量打包 (ps_clouds lightPack pass, 2×2): 合成端逐像素
    // 用**当帧**太阳状态重光照 dome 散射基 → 移动太阳云光影当帧跟上。
    // 小图不可用 → 必须停云合成 (散射基 ×光照0 = 黑云); 输入未变则复用。
    const bool lightPackOk = (cb.cloudOn > 0.5f) ? dispatchCloudLightPack(cb) : true;
    if (!lightPackOk) cb.cloudOn = 0.0f;
    // (#2873) 远距大气透视 distKm 与 march t0 同源 = show 自己的冻结云底高度
    // (无 show 时回退实时滑条, 该帧本无云内容)
    cb.cloudBaseF = (s_domeShow >= 0) ? s_showSnap.altitude : p.cloudAltitude;
    // (#2865) 裁剪开关 (r23.x): show **与** prev 烘焙皆空 (crossfade 两侧都无
    // 天然云) + 场有内容 + 参数突变已过稳定窗 (盒几何与该纹理烘焙同源)。投影
    // 失败/AABB 触域钳位时置 false = 不裁剪 (宁慢勿切, 旧在此情形仍裁 → 云被
    // 矩形硬切「部分消失」)。
    bool clipOk = s_showBakedEmpty && s_prevBakedEmpty && s_trailOn &&
                  s_trailEnergy > 0.01f && s_domeReady &&
                  (now - s_shapeEditT > (std::max)(s_cycleDur, 0.25));
    cb.cloudClip = 0.0f;
    // #2804 trail 合成裁剪盒 / (#2804/#13987) override mask 采样域: trail 场
    // AABB (stamp 时 6×lM+512m 保守扩展已含笔迹半径) 的屏幕投影包络。
    // #2865: 3×3 网格逐点取柱顶仰角 (旧只角点 → 视域内含相机时柱顶跨度被低估,
    // 柱上部被裁 = 「部分消失」), 任一投影失败或 AABB 触钳位 → 退化为不裁剪。
    cb.trailBox[0] = 2.0f; cb.trailBox[1] = 2.0f;
    cb.trailBox[2] = -1.0f; cb.trailBox[3] = -1.0f;   // 禁用态 (x>z)
    if (s_trailOn && s_trailEnergy > 0.01f && (clipOk || s_liveDirtyAny) &&
        s_trailAabbMin[0] <= s_trailAabbMax[0]) {   // (#2804/#13987) live脏块时
        const float mg = 512.0f;
        const float x0 = s_trailAabbMin[0] - mg, x1 = s_trailAabbMax[0] + mg;
        const float z0 = s_trailAabbMin[1] - mg, z1 = s_trailAabbMax[1] + mg;
        float u0 = 2.0f, v0 = 2.0f, u1 = -1.0f, v1 = -1.0f;
        // #2851 立柱向上跨度: 场点 → 该柱位视线仰角 θ, 柱顶仰角
        // θ_top=atan(tanθ·(1+rodH/baseAlt)); v 上界必须含 θ_top+δ
        const float baseAltB = (std::max)(p.cloudAltitude, kTrailBaseFloorM);
        const float rodHB = trailRodTopFrac(p) * p.cloudThickness;
        const float fvB = p.fovVRad();
        const float mgAng = (std::max)(s_trailGrowPx * fvB / (std::max)(xf.dh, 1e-4f),
                                       0.01f);
        bool boxFail = s_trailAabbMin[0] <= -40959.0f ||
                       s_trailAabbMax[0] >= 40959.0f ||
                       s_trailAabbMin[1] <= -40959.0f ||
                       s_trailAabbMax[1] >= 40959.0f;   // 域钳位 = 场域可能更大
        const float gx[3] = { x0, 0.5f * (x0 + x1), x1 };
        const float gz[3] = { z0, 0.5f * (z0 + z1), z1 };
        for (int i = 0; i < 3 && !boxFail; i++)
            for (int j = 0; j < 3 && !boxFail; j++) {
                float u, v;
                if (!cloudXZToUV(gx[i], gz[j], p, st, xf, u, v)) {
                    boxFail = true;   // 投影失败 → 不裁剪 (宁慢勿切)
                    break;
                }
                u0 = (std::min)(u0, u); v0 = (std::min)(v0, v);
                u1 = (std::max)(u1, u); v1 = (std::max)(v1, v);
                float horizK = sqrtf(gx[i] * gx[i] + gz[j] * gz[j]);
                if (horizK < 1.0f) { boxFail = true; break; }   // 域内含相机/天顶
                float thTop = trailRodTopTheta(trailXZToPitch(horizK), baseAltB, rodHB)
                              + mgAng;
                v0 = (std::min)(v0, st.horizonV - (std::min)(thTop, 1.5608f) / fvB);
            }
        // 本帧 stamp 的立柱跨度矩形 (图片UV, addStamp/3D注入端算得) 取并集
        if (s_trailSbMax[0] >= s_trailSbMin[0]) {
            u0 = (std::min)(u0, s_trailSbMin[0]); u1 = (std::max)(u1, s_trailSbMax[0]);
            v0 = (std::min)(v0, s_trailSbMin[1]); v1 = (std::max)(v1, s_trailSbMax[1]);
        }
        if (!boxFail && u1 >= u0 && v1 >= v0) {
            cb.trailBox[0] = u0; cb.trailBox[1] = v0;
            cb.trailBox[2] = u1; cb.trailBox[3] = v1;
            cb.cloudClip = clipOk ? 1.0f : 0.0f;
        } else {
            cb.trailBox[0] = 2.0f; cb.trailBox[1] = 2.0f;
            cb.trailBox[2] = -1.0f; cb.trailBox[3] = -1.0f;   // 退化: 不裁剪
            cb.cloudClip = 0.0f;
        }
    }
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
        // #2793 R 构造迁 weather::celestialRotMatrix (星场/行星/月亮/星座
        // 连线共球同源唯一实现 — 双份实现漂移即两坐标系分裂根源, 历史轮次
        // 推导注释随迁 weather_system.cpp)
        float R[3][3];
        weather::celestialRotMatrix(st.timeOfDay, R);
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
            // #13708-2b: λ 随游戏天**递减** — 恢复 #2100 标定 (风主实测
            // 0.36.24 递增方向反了; 上轮 Rᵀ 翻转推导有误, 观感基准=与日月
            // 西移同向, 递减才正确)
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
            // #9656七轮: 行星原"脱离天球旋转(不乘 A)" = 独立公转体系;
            // #2762 (风主令: 右键转天球月亮行星没有转): 行星挂天球随转;
            // #2793 挂球方向根修 (风主令#13706 两坐标系): 旧 R·p 与星场
            // (恒星世界方向=Rᵀ·sd, rq=R·rd 之逆) 互逆 → 拖动时行星与星场
            // 反向旋转。改 Rᵀ·p — 与恒星同球同转 (公转相位 gDays 独立保留)
            dst[i][0] = R[0][0] * ex + R[1][0] * ey + R[2][0] * ez;
            dst[i][1] = R[0][1] * ex + R[1][1] * ey + R[2][1] * ez;
            dst[i][2] = R[0][2] * ex + R[1][2] * ey + R[2][2] * ez;
            dst[i][3] = kPlanets[i].amp;
        }
        // #2887 木/土星环平面法向 (真实特征): 木星环倾角3°(≈躺黄道面,
        // 法向=黄道面法向); 土星自转轴倾角26.7°, 北极黄道系固定指向
        // (黄经79.5°, 黄纬63.3°=90°-26.7°)。与行星方向同链: 黄道系→
        // 赤道系(同上式)→kStarAlign·kPlanetAlign 锚定→Rᵀ 挂天球随转。
        {
            const float iS = 26.7f * 3.14159265f / 180.0f;
            const float lS = 79.5f * 3.14159265f / 180.0f;
            const float nEcl[2][3] = {
                { 0.0f, 0.0f, 1.0f },                                   // 木: 黄道面法向
                { sinf(iS) * cosf(lS), sinf(iS) * sinf(lS), cosf(iS) },  // 土: 自转轴北极
            };
            float* rgDst[2] = { cb.ringJ, cb.ringS };
            for (int j = 0; j < 2; j++) {
                // 黄道系→赤道系 (与行星同式: y'=y·cosE-z·sinE, z'=y·sinE+z·cosE)
                float ex0 = nEcl[j][0];
                float ey0 = nEcl[j][1] * cosf(epsE) - nEcl[j][2] * sinf(epsE);
                float ez0 = nEcl[j][1] * sinf(epsE) + nEcl[j][2] * cosf(epsE);
                // 锚定链 kPlanetAlign·(kStarAlign·n) (与行星同式)
                float tx = kStarAlign[0][0] * ex0 + kStarAlign[0][1] * ey0 +
                           kStarAlign[0][2] * ez0;
                float ty = kStarAlign[1][0] * ex0 + kStarAlign[1][1] * ey0 +
                           kStarAlign[1][2] * ez0;
                float tz = kStarAlign[2][0] * ex0 + kStarAlign[2][1] * ey0 +
                           kStarAlign[2][2] * ez0;
                float ex = kPlanetAlign[0][0] * tx + kPlanetAlign[0][1] * ty +
                           kPlanetAlign[0][2] * tz;
                float ey = kPlanetAlign[1][0] * tx + kPlanetAlign[1][1] * ty +
                           kPlanetAlign[1][2] * tz;
                float ez = kPlanetAlign[2][0] * tx + kPlanetAlign[2][1] * ty +
                           kPlanetAlign[2][2] * tz;
                // wd=Rᵀ·n (与行星同式, 挂天球同转)
                rgDst[j][0] = R[0][0] * ex + R[1][0] * ey + R[2][0] * ez;
                rgDst[j][1] = R[0][1] * ex + R[1][1] * ey + R[2][1] * ez;
                rgDst[j][2] = R[0][2] * ex + R[1][2] * ey + R[2][2] * ez;
                rgDst[j][3] = 1.0f;
            }
        }
        // #2762 天体交互帧快照 (命中测试: 滚轮缩放盘径/悬停星名 toast)
        s_hit.valid = true;
        s_hit.xf = xf;
        s_hit.horizonV = st.horizonV;
        s_hit.fovV = p.fovVRad();
        memcpy(s_hit.rot, R, sizeof(R));
        memcpy(s_hit.sunDir, st.sunDir, sizeof(s_hit.sunDir));
        memcpy(s_hit.moonDir, st.moonDir, sizeof(s_hit.moonDir));
        for (int i = 0; i < 4; i++)
            memcpy(s_hit.planetDir[i], cb.planet0 + i * 4, sizeof(float) * 3);
        s_hit.dayF = st.dayF;
        s_hit.starInt = p.starIntensity;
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
    // (#2908 节奏根修 v4) wall-clock 揭示 (时间均滑): 分母 s_blendDur = 本轮
    // 实测周期 (轮换处先更新后取值) — 揭示率恒等于真实烘焙节拍; 轮换不等
    // blend (Δz≈0.053 截断不可见) → 无冻结段/无振荡/无锁死。见轮换处注释。
    cb.cloudBlend = (cloudPrev && s_swapT > 0.0 && s_blendDur > 1e-3)
        ? (float)std::min(1.0, (now - s_swapT) / s_blendDur) : 1.0f;
    // (#2804/#13987) 脏块 live 直写激活标记: 合成端对 live 场新材质 (<live窗)
    // blend 即时拉满呈现; 窗≈2.2×周期 (烘焙轮换完成 ≈2 周期) 后交还 crossfade
    cb.trailLive[0] = s_liveDirtyAny ? 1.0f : 0.0f;
    cb.trailLive[1] = (float)std::clamp(2.2 * s_cycleDur, 1.0, 4.0);
    // #2851 z=云底基准高度(地板后) w=柱高 famTop·thk → 合成端 mask 按立柱跨度
    // (cGen 两点采样) 覆盖整根棍, 使生成/驱散均即时呈现 (#14288)
    cb.trailLive[2] = (std::max)(s_showSnap.altitude, kTrailBaseFloorM);
    cb.trailLive[3] = trailRodTopFracAlt(s_showSnap.altitude, s_showSnap.thickness)
                      * s_showSnap.thickness;
    // (#3139) advection 回查风 = 各纹理**自己的冻结风** (与其烘焙域同源):
    // 旧用实时风 — 风滑条拖动期实时风持续变而 show/prev 域是各自冻结风烘的
    // → 回查与烘焙域错位 = 云位置偏移, 轮换时错位校正 = 移动回退抖动。
    // 冻结风下: 恒风时与旧一致; 风变时 prev/show 各自精确对齐自己域, 新风
    // 域经轮换 crossfade 平滑过渡。cloudAltM 同理已取 show 冻结值 (#2865)。
    cb.cloudWind2[0] = s_showSnap.windX * s_showSnap.advectK;   // (#3139) 冻结帽k
    cb.cloudWind2[1] = s_showSnap.windZ * s_showSnap.advectK;
    cb.cloudWindPrev2[0] = s_prevSnap.windX * s_prevSnap.advectK;
    cb.cloudWindPrev2[1] = s_prevSnap.windZ * s_prevSnap.advectK;
    // advection 基准面 = 板中 (alt+0.35·thick): 云体可视质量集中处,
    // 上下半板视差误差对称相消 (旧用板底 → 上板特征角误差~1°=近景回缩)。
    // (#2865) 取 show 自己的冻结参数 — 显示位移必须与该纹理烘焙时的基准面同源
    // (#3139) cloudAltM = 层体**精确中面** (alt+0.5thick): 回查/烘焙重投影的体积
    // 误差 = wind·age·|h−锚|/锚 — 锚=板底时厚层(h=alt+thick)误差放大 thick/alt 倍
    // (本场景 5870/600≈9.8×, 每轮换周期误差摆动 = 回退抖动+crossfade重影根因);
    // 锚=中面使误差对层体上下对称 (max=0.5thick/中面), 数量级最小。
    cb.cloudAltM = s_showSnap.altitude + s_showSnap.thickness * 0.5f;
    // 云合成仰角门限: 按云底高度/40km far 推导 — 云底=0 → 放宽到贴地平线
    // (风主令), 云底高时维持旧 0.02 (march 端 far 自裁, 观感不变)
    cb.cloudGateY = (std::max)(0.0015f, (std::min)(0.02f, p.cloudAltitude / 40000.0f));
    cb.ageShow = (float)std::max(0.0, st.timeSec - (s_showT > 0 ? s_showT : st.timeSec));
    cb.agePrev = (float)std::max(0.0, st.timeSec - (s_prevT > 0 ? s_prevT : st.timeSec));
    // (#2865) 诊断: 合成门控/裁剪/盒/时基等状态快照
    s_diag.cloudOn = cb.cloudOn;
    s_diag.clipOn = cb.cloudClip;
    memcpy(s_diag.box, cb.trailBox, sizeof(s_diag.box));
    s_diag.aabbMin[0] = s_trailAabbMin[0]; s_diag.aabbMin[1] = s_trailAabbMin[1];
    s_diag.aabbMax[0] = s_trailAabbMax[0]; s_diag.aabbMax[1] = s_trailAabbMax[1];
    s_diag.showEmpty = s_showBakedEmpty;
    s_diag.prevEmpty = s_prevBakedEmpty;
    s_diag.liveDirty = s_liveDirtyAny;
    s_diag.domeReady = s_domeReady;
    s_diag.ageShow = cb.ageShow;
    s_diag.agePrev = cb.agePrev;
    s_diag.cycleDur = s_cycleDur;
    s_diag.blendDur = s_blendDur;
    s_diag.trailEnergy = s_trailEnergy;
    // (#3139) 坐标链取证: 回查连续性数值分析 (cloud_diag RPC 采样序列)
    s_diag.timeSec = st.timeSec;
    s_diag.showT = s_showT;
    s_diag.prevT = s_prevT;
    s_diag.swapT = s_swapT;
    s_diag.blend = cb.cloudBlend;
    s_diag.showWind[0] = cb.cloudWind2[0];
    s_diag.showWind[1] = cb.cloudWind2[1];
    s_diag.prevWind[0] = cb.cloudWindPrev2[0];
    s_diag.prevWind[1] = cb.cloudWindPrev2[1];
    s_diag.realWind[0] = st.cloudWindX * s_advectK;
    s_diag.realWind[1] = st.cloudWindZ * s_advectK;
    s_diag.showAltMid = cb.cloudAltM;
    s_diag.sunDirD[0] = cb.sunDir[0];
    s_diag.sunDirD[1] = cb.sunDir[1];
    s_diag.sunDirD[2] = cb.sunDir[2];
    // (#3139) 拉伸/回退数值检测: 平板几何视在角速度 ω(θ)=|wind|·sin²θ/altBase
    // (rad/s→deg/s)。跨仰角差动剪切 = 「拉伸变斜长」的直接量化；锚点误差
    // (age+captureT)−timeSec 应恒≈0 (代数相消), 偏离即回退跳变源。
    {
        const float altB = std::max(cb.cloudBaseF, 1.0f);
        const float wMag = std::hypot(s_diag.realWind[0], s_diag.realWind[1]);
        static const float kThetaDeg[6] = {5, 15, 30, 45, 60, 85};
        for (int i = 0; i < 6; i++) {
            float s = std::sin(kThetaDeg[i] * 3.1415926f / 180.0f);
            s_diag.omega[i] = wMag * s * s / altB * (180.0f / 3.1415926f);
        }
        s_diag.shearRatio = s_diag.omega[5] / std::max(s_diag.omega[0], 1e-4f);
        s_diag.anchorErrShow = (s_showT > 0) ? (cb.ageShow + s_showT - st.timeSec) : 0.0;
        s_diag.anchorErrPrev = (s_prevT > 0) ? (cb.agePrev + s_prevT - st.timeSec) : 0.0;
        s_diag.evolve = p.cloudEvolve;
        s_diag.dzEst = 2.2f * 0.15f * p.cloudEvolve * (float)s_cycleDur;
    }
    // #2793 hover 星座 → GPU 星点加亮门控 (r18.z; 0=无; 星点σ/亮度×1.3
    // #13708-6 — 全显不再经此字段)
    cb.hoverCon = (float)(s_astroHoverCon > 0 ? s_astroHoverCon : 0);
    // #13708-5 连线绘制域独立 (全显时 hover 不清连线):
    // 全显=999 全部 / 否则=hover 单星座 / 无=0
    const float lineCon =
        s_showAllCons.load(std::memory_order_relaxed)
            ? 999.0f
            : (float)(s_astroHoverCon > 0 ? s_astroHoverCon : 0);
    cb.lineCon = lineCon;
    // #13708-2 连线 GPU 数据每帧填充 (tile CSR — 像素只查本瓦片, 500fps令)
    // (R 在上方天球块作用域内已快照到 s_hit.rot — 同帧同矩阵)
    fillConLineGPU(lineCon, s_hit.rot, s_hit.xf.dw, s_hit.xf.dh);
    // #2191 布料变形场: 全图布料激活帧启用天空 UV 校正 (跟随晃动);
    // 未激活帧 deformOn=0 — shader 不访问 t12, null 绑定安全
    int deformDiv = 0;
    ID3D11ShaderResourceView* deformSrv =
        (ID3D11ShaderResourceView*)getDeformFieldForPostFX(deformDiv);
    cb.deformOn = (deformSrv && deformDiv >= 2) ? 1.0f : 0.0f;
    cb.deformDiv = (float)deformDiv;
    cb.moonDiskSz = p.moonDiskSize;   // #2762 滚轮悬停缩放 (默认1.24)
    cb.aqMode = (float)aq::effectiveMode();   // #2281 I5: 低档云采样降级分支 (#2316: 等效档)
    // t18 (#2804/#13987): trail 活场 (live直写 override mask 采样; 未激活帧
    // null 绑定 = shader 不采样, 安全)
    ID3D11ShaderResourceView* trailLiveSrv =
        s_liveDirtyAny ? s_trail[s_trailCur].srv : nullptr;
    // (#2873) t19 = 云重光照常量小图 (cloudOn 帧必绑; 未绑定时 shader 不采样)
    ID3D11ShaderResourceView* cloudLightSrv =
        (cb.cloudOn > 0.5f) ? s_cloudLight.srv : nullptr;
    // (#3139十轮) t20 = 低频 hEff 场 (cloudOn 帧必绑; 初始填 0 → shader
    // 采样 0 回退中面锚 cloudAltM, 安全)
    ID3D11ShaderResourceView* hEffSrv =
        (cb.cloudOn > 0.5f) ? s_hEffSrv : nullptr;
    ID3D11ShaderResourceView* srvs[21] = { scenesnap::srv(), cloudShow, skySrv,
                                           obstActive ? fxcurvemask::srv(fxcurvemask::Slot::Obstacle) : skySrv,
                                           forestActive ? fxcurvemask::srv(fxcurvemask::Slot::Forest) : skySrv,
                                           grassActive ? fxcurvemask::srv(fxcurvemask::Slot::Grass) : skySrv,
                                           s_starSrv, cloudPrev,
                                           // (#3082) 微星未就绪期 t8/t9 绑星表占位
                                           // (见 ensureMicroBuf 注释: 格式兼容零可见副作用)
                                           s_microSrv ? s_microSrv : s_starSrv,
                                           s_microCellSrv ? s_microCellSrv : s_starCellSrv,
                                           s_starCellSrv,
                                           waterActive ? fxcurvemask::srv(fxcurvemask::Slot::Ripple)
                                                       : skySrv,   // t11 水面mask(#10112 天空优先级最低)
                                              deformSrv,
                                              s_meanRGSrv,   // t12布料变形场(#2191) | t13均值GPU归约sum,cnt(#2316)
                                              s_conSegSrv, s_conTileSrv, s_conRefSrv,   // t14/15/16 #2793 连线 tile 索引
                                              // #2795二分诊断 FCC_SKYLUT_OFF=1: t17 置 null → ps_sky LUT
                                              // 查表 A=0 回退解析链 (闪烁/色变根源二分开关)
                                              (!([] {
                                                   const char* e = fcc::envGet("FCC_SKYLUT_OFF");
                                                   return e && *e && *e != '0';
                                               }())
                                                   ? (ID3D11ShaderResourceView*)dx11ocean::radLutSrv()
                                                   : nullptr),
                                                trailLiveSrv, cloudLightSrv,
                                                hEffSrv };   // t20 #3139十轮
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
    // ── (#2804) 天空 bbox 先算: 光照后 dirty 用「图片bbox − 天空bbox」差集
    // (≤4矩形) — 天空域紧随 ps_sky 覆盖重同步, 中间那次全屏拷贝的天空部分
    // 纯浪费 (4K 天空域≈50%屏 ≈ 省 ~0.2ms/帧)。
    int skyScX = -1, skyScY = -1, skyScW = -1, skyScH = -1;
    // (#2316风主: 中低特效云层仍贵) 天空合成 bbox scissor — 天空线框
    // mask 外像素纯直通, ps_sky 在那里不产生差异输出, 跳过执行
    // (4K 下天空通常占 30-60% 面积 → 合成 pass 成本等比降)。bbox 变换
    // 与 ocean 同源 (fxcurvemask::getBoundsUV + ImageXform 逆变换),
    // 外扩 8px 覆盖 edgeFade 渐变带与 mask 线性采样余量。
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
            // (#3072③) 外扩量必须覆盖 mask 羽化带全宽: scissor 底边落在羽化中段时该行
            // blend≈0.5 混入天空色而带外是纯场景 → 横贯全宽的硬线。ps_sky 羽化半径
            // skBlurR = lerp(1.5/1024, 0.014, edgeFade) 为 UV 单位 → 按显示尺寸折算像素。
            const float efFade = (std::min)(1.0f, (std::max)(0.0f, cb.edgeFade));
            const float blurUv = 1.5f / 1024.0f + (0.014f - 1.5f / 1024.0f) * efFade;
            const float marg =
                (8.0f + blurUv * (std::max)(xf.dw, xf.dh)) * (s_abMarginK > 0.f ? s_abMarginK : 1.0f);
            minX -= marg; minY -= marg; maxX += marg; maxY += marg;
            int cx0 = (std::max)(0, (int)floorf(minX));
            int cy0 = (std::max)(0, (int)floorf(minY));
            int cx1 = (std::min)(g_dx11.width, (int)ceilf(maxX));
            int cy1 = (std::min)(g_dx11.height, (int)ceilf(maxY));
            if (cx1 > cx0 && cy1 > cy0) {
                skyScX = cx0; skyScY = cy0;
                skyScW = cx1 - cx0; skyScH = cy1 - cy0;
            }
        }
    }
    // (#3072③) **光照生效(昼夜/闪电打光)时不做 bbox scissor**: scissor 底边处 ps_sky 输出
    // (lerp(sceneG,skyOut,blend))与带外 ps_light 写的内容不连续 → 横贯全宽的暗线; 单纯
    // 加大外扩只是把缝搬走。光照≈0(白天等效直通)时保留 #2316 scissor 优化。
    if (cb.lightInfluence > 0.001f) { skyScX = -1; skyScY = -1; skyScW = -1; skyScH = -1; }
    // (#3072③) scissor/光照诊断快照 (env 只读, 定位硬横线归属)
    registerSkyAbEnv();
    if (s_abNoScissor > 0.5f) { skyScX = -1; skyScY = -1; skyScW = -1; skyScH = -1; }
    s_diagSc[0] = skyScX; s_diagSc[1] = skyScY;
    s_diagSc[2] = skyScW; s_diagSc[3] = skyScH;
    s_diagLightInfl = cb.lightInfluence;
    registerSkyDiagEnv();
    {
        const bool wantLight = cb.lightInfluence > 0.001f && s_psLight != nullptr;
        if (wantLight) {
            gpuDbgRegister(kGpuDbgSkyLight, "sky_light");
            GPU_DBG_SCOPE(kGpuDbgSkyLight);   // (#2727诊断) ps_light 子段
            ID3D11ShaderResourceView* lsrv[16] = {};
            lsrv[0] = scenesnap::srv();    // t0: 图片渲染原样 (共享快照)
            lsrv[13] = s_meanRGSrv;        // t13: 均值GPU归约 (亮度自适应)
            // (#2873 风主令#14446④) t14 = 云 dome show: ps_light 按太阳/天顶
            // 方向采样 a(=1-T 遮挡) 得场景云影; dome 未建时占位 (cloudOn=0 不采)
            lsrv[14] = cloudShow ? cloudShow : s_meanRGSrv;
            // (#3139十轮b) t15 = 云 dome prev (云影 crossfade 对; prev 空窗时
            // cloudBlend=1 → 不采样, 占位安全)
            lsrv[15] = cloudPrev ? cloudPrev : s_meanRGSrv;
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
            // (#2795) ps_light 白天快路径 gamma 折叠: sat/con 恒等 (shader 端
            // 0.003 阈值同式判定) + 夜因子≈0 (adapt/nightTint 精确恒等, GPU
            // meanLum 无需预算) + 无闪电 → gamma 往返 pow×2 折叠为 CPU 预算
            // 的单乘系数 (pow(pow(x,2.2)*k,1/2.2)=x·pow(k,1/2.2) 精确等价,
            // 每像素省 ~36 ALU)。其余状态回退 shader 原链 (r17.w=0)。
            CBSky cbLight = cb;
            // (#2873④) 场景云影强度 → r23.z (weather.cloudShadow, 与海面云影
            // 同参数); dome 未就绪/无云 → 0 = shader 端整段跳过。
            // (#3139) r23.zw 字段更名为 cloudWindPrev2 (ps_sky 语义): ps_light
            // 布局中 r23.zw 复用为云影强度/层底仰角 — 两 shader 各自 Map 写,
            // 互不冲突 (同 r17 复用模式)。
            cbLight.cloudWindPrev2[0] = (cb.cloudOn > 0.5f) ? p.cloudShadow : 0.0f;
            // (#2873 风主令#14506①) 层底视仰角 tan = cloudBaseF/(0.35·farM) —
            // ps_light 遮挡份额按太阳位于层底上/下门控 (与 ps_clouds sunBelowLayer
            // 同几何; farM=40km 与 CBClouds.farKm 同口径)
            cbLight.cloudWindPrev2[1] = cb.cloudBaseF / (40.0f * 1000.0f * 0.35f);
            // (#3139八轮b) 云影遮挡查询 = 太阳/天顶方向的 advection 回查 oct
            // uv (CPU 预算, r18 复用槽 — ps_light 声明 r18 但不消费 ps_sky 的
            // ageShow/agePrev/hoverCon/lineCon 原值, 各自 Map 写互不冲突)。
            // 旧直查 oct(sunDir)/oct(天顶) = dome 快照烘焙域: 轮换换内容域 →
            // occlSun/occlUp 每周期值跳变 (云团边界扫过太阳方向时尤剧) =
            // 场景云影 0.2s 周期明暗抖动。回查后内容恒对齐 now 域 → 跨轮换
            // 连续 (与 ps_sky 主合成/sunCloudA 同 advection 口径; CPU 端锚面
            // 近似仅余体积误差 55m → 云影深度微偏, 无跳变)。
            {
                const float altM = cb.cloudAltM;
                const float agx = cb.cloudWind2[0] * cb.ageShow;
                const float agz = cb.cloudWind2[1] * cb.ageShow;
                auto octUV = [](float dx, float dy, float dz,
                                float& u, float& v) {
                    const float kR = 0.70710678f;
                    const float rx = dx * kR - dz * kR;
                    const float ry = dy;
                    const float rz = dx * kR + dz * kR;
                    const float s1 = fabsf(rx) + fabsf(ry) + fabsf(rz) + 1e-9f;
                    const float X = rx / s1, Z = rz / s1;
                    u = (X + Z + 1.0f) * 0.5f;
                    v = (Z + 1.0f - X) * 0.5f;
                };
                // 太阳方向: pB = sunDir·altM/sunDir.y − wind·age (pB.y=altM)
                const float sy = (std::max)(cb.sunDir[1], 0.02f);
                const float bx = cb.sunDir[0] * (altM / sy) - agx;
                const float bz = cb.sunDir[2] * (altM / sy) - agz;
                float l = sqrtf(bx * bx + altM * altM + bz * bz) + 1e-9f;
                octUV(bx / l, altM / l, bz / l,
                      cbLight.ageShow, cbLight.agePrev);
                // 天顶: pB = (−agx, altM, −agz)
                l = sqrtf(agx * agx + altM * altM + agz * agz) + 1e-9f;
                octUV(-agx / l, altM / l, -agz / l,
                      cbLight.hoverCon, cbLight.lineCon);
                // (#3139十轮b) prev 域同式回查 (r21=trailBox 本 pass 不消费,
                // 复用槽): prev 自己的冻结风·agePrev + 同中面锚 — ps_light
                // cloudShadowMul 与主合成 crossfade 配对, 消除轮换帧云影跳变
                {
                    const float pgx = cb.cloudWindPrev2[0] * cb.agePrev;
                    const float pgz = cb.cloudWindPrev2[1] * cb.agePrev;
                    float pbx = cb.sunDir[0] * (altM / sy) - pgx;
                    float pbz = cb.sunDir[2] * (altM / sy) - pgz;
                    l = sqrtf(pbx * pbx + altM * altM + pbz * pbz) + 1e-9f;
                    octUV(pbx / l, altM / l, pbz / l,
                          cbLight.trailBox[0], cbLight.trailBox[1]);
                    l = sqrtf(pgx * pgx + altM * altM + pgz * pgz) + 1e-9f;
                    octUV(-pgx / l, altM / l, -pgz / l,
                          cbLight.trailBox[2], cbLight.trailBox[3]);
                }
            }
            {
                const float nightF = 1.0f - cb.dayF;
                const float duskF = expf(-fabsf(cb.sunDir[1]) * 5.5f);
                const float stormV = cb.cloudCoverage < 0.55f ? 0.0f
                    : cb.cloudCoverage > 1.0f ? 1.0f
                    : (cb.cloudCoverage - 0.55f) / 0.45f;
                const float stormSm = stormV * stormV * (3.0f - 2.0f * stormV);
                const float sat = (1.0f + (1.18f - 1.0f) * (duskF * 0.65f)) *
                                  (1.0f + (0.88f - 1.0f) * (stormSm * 0.7f));
                const float con = 1.0f + (1.06f - 1.0f) * (duskF * 0.4f);
                const bool fast = nightF <= 0.001f &&
                                  fabsf(sat - 1.0f) <= 0.003f &&
                                  fabsf(con - 1.0f) <= 0.003f &&
                                  cb.flash <= 0.001f &&
                                  // #2795二分诊断 FCC_LIGHTKG_OFF=1: 回退原链
                                  !([] {
                                       const char* e = fcc::envGet("FCC_LIGHTKG_OFF");
                                       return e && *e && *e != '0';
                                   }());
                if (fast) {
                    // (#2873②) 与 ps_light sceneLight 同式: turb=0 低日金色时刻增亮
                    // (快路径只在 dayF=1 生效, 此处 golden≤0.54 → 增益≤1.32)
                    float gv = (cb.sunDir[1] - 0.02f) / 0.28f;
                    gv = (std::max)(0.0f, (std::min)(1.0f, gv));
                    const float golden = 1.0f - gv * gv * (3.0f - 2.0f * gv);
                    const float clean = 1.0f - (std::min)((std::max)(cb.turbidity / 5.0f, 0.0f), 1.0f);
                    const float inten =
                        expf(-0.045f * powf((std::max)(cb.turbidity, 0.0f), 1.3f)) *
                        (1.0f + 0.6f * golden * clean);
                    // (#14948根修) 旧 storm=lerp(1,0.52,stormSm) 与 ps_light cloudShadowMul
                    // 双重计入云量遮挡 ⇒ 满铺云照片只剩≈1/3亮度; 遮挡唯一权威=shK(GPU侧),
                    // CPU快路径同式删除该乘子(两侧保持数学等价)。
                    const float wDusk = duskF * 0.9f;
                    float tint[3] = {1.0f + (1.14f - 1.0f) * wDusk,
                                           1.0f + (0.72f - 1.0f) * wDusk,
                                           1.0f + (0.42f - 1.0f) * wDusk};
                    const float L = cb.lightInfluence;
                    float* r17 = &cbLight.cloudWind2[0];   // r17 复用 (ps_light 视角
                    for (int ci = 0; ci < 3; ci++) {        // = kG.xyz/w, 与 ps_sky
                        const float k0 = inten * tint[ci] * cb.exposure;  // 云风域各自 Map 写)
                        const float kEff = 1.0f + (k0 - 1.0f) * L;   // lerp(1,k0,L)
                        r17[ci] = powf(kEff, 1.0f / 2.2f);
                    }
                    r17[3] = 1.0f;   // lightKGOn
                } else {
                    float* r17 = &cbLight.cloudWind2[0];
                    r17[0] = r17[1] = r17[2] = 0.0f;
                    r17[3] = 0.0f;
                }
            }
            drawQuad(rtv, g_dx11.width, g_dx11.height, s_psLight, lsrv, 16,
                     s_cbSky, &cbLight, sizeof(cb), lscX, lscY, lscW, lscH);
            // 光照后主 RT → 共享快照: 图片 bbox 增量同步 (bbox 外主 RT 未被
            // 写, 快照仍=主 RT 值, SYNCED 保持); 先解绑 OM 同旧版拷贝路径
            ID3D11RenderTargetView* nullRtv = nullptr;
            g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
            if (lscX >= 0) {
                // (#2873 风主令#14446③) 光照后同步**整个图片 bbox** — 旧优化
                // 「图片bbox − 天空bbox」让天空 bbox 内部永不被光照刷新: ps_sky
                // 对 mask<0.004 (线框外但在 bbox 矩形内) 的像素直通快照, 该快照
                // 只被上一帧 ps_sky 的同一直通覆盖 → 天空线框与 bbox 底边之间的
                // 图片**完全不吃天气光照** = 「上下明暗分界线(非天空线框边界),
                // 分界线与线框之间亮度计算错误」(风主实测 ΔL≈27, bbox底+8px)。
                // 省下的 ~0.2ms/帧天空域拷贝以正确性为先取消。
                const int lbox[4] = { lscX, lscY, lscX + lscW, lscY + lscH };
                scenesnap::dirty(lbox);
            } else {
                scenesnap::dirtyAll();   // 图片 bbox 失效兜底 → 全屏同步
            }
        }
        // 昼间 (lightInfl≈0 恒等): 快照仍=帧首基底未被写, ps_sky 的 t0
        // 直接复用 (零拷贝, 等价旧版昼间 src 直拷)。
    }
    // (#2316令1方案①) 中低档合成降分辨率: ps_sky→半分RT→blit上采样
    // 回主RT (High 档 s_skyLoRtv=nullptr 走原全分辨率路径, 画质不动)
    ensureSkyLoRT(g_dx11.width, g_dx11.height);
    gpuDbgRegister(kGpuDbgSkySky, "sky_sky");
    GPU_DBG_SCOPE(kGpuDbgSkySky);   // (#2727诊断) ps_sky+上采样子段
    const bool skyLo = (s_skyLoRtv && s_psSkyUp && skyScX >= 0);
    // (#3074) skyScX<0 (#3072③ 光照生效全屏形态) 禁用 skyLo 降分: ps_sky 域外
    // discard (图片域外不写) 在 skyLo RT 上保留旧帧内容, 全屏上采样 blit 把
    // skyLo 陈旧值铺回主 RT = 残留经 skyLo 复发; 全屏形态直连主 RT 全分辨率。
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
    drawQuad(skyLo ? s_skyLoRtv : rtv,
             (int)(g_dx11.width * loK), (int)(g_dx11.height * loK),
               s_psSky, srvs,
               (cloudLightSrv || trailLiveSrv || hEffSrv) ? 21   // t18 trail活场(#2804) /
                                                       // t19 云重光照常量(#2873) /
                                                       // t20 低频hEff场(#3139十轮)
            : (s_conSegSrv || srvs[17]) ? 18        // t14-16 连线 / t17 LUT
              : (s_starSrv || waterActive || deformSrv || s_meanRGSrv) ? 14 : 8,
              s_cbSky, &cb,
              sizeof(cb), scX, scY, scW, scH);
    if (skyLo) {
        // 上采样 blit: skyLo → 主 RT (bbox 区域双线性; 全屏 quad + 原
        // scissor — bbox 外不写, 保持图片区)
        ID3D11ShaderResourceView* upSrvs[1] = { s_skyLoSrv };
        drawQuad(rtv, g_dx11.width, g_dx11.height, s_psSkyUp, upSrvs, 1,
                 nullptr, nullptr, 0, skyScX, skyScY, skyScW, skyScH);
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
    // (#2873) 云重光照常量小图 (2×2, ps_sky t19) — 关闭释放并复位有效态
    SAFE_RELEASE(s_cloudLight.srv);
    SAFE_RELEASE(s_cloudLight.rtv);
    SAFE_RELEASE(s_cloudLight.tex);
    s_lightPackValid = false;
    destroyMeanRT();
    destroySkyLoRT();          // (#2316令1方案①) 低分合成 RT
    SAFE_RELEASE(s_psSkyUp);   // blit PS (热重载链)
    destroyTrailRT();          // #2663 云轨迹交互场
    SAFE_RELEASE(s_psTrail);   // 热重载链 (与 RT 分离: 闭场时 shader 可存活)
    SAFE_RELEASE(s_psTrailGen);   // (#2870) 生成链热重载
    SAFE_RELEASE(s_psTrailRad);
    dx11worley::shutdown();   // #9656二轮: worley图集共享方之一 (sky先释放)
    SAFE_RELEASE(s_starBuf);   // #9656二轮 亮星星表
    SAFE_RELEASE(s_starSrv);
    SAFE_RELEASE(s_starCellBuf);   // #风主十一轮 桶索引
    SAFE_RELEASE(s_starCellSrv);
    SAFE_RELEASE(s_conSegBuf);    // #2793 星座连线 GPU 动态数据 (t14/15/16)
    SAFE_RELEASE(s_conSegSrv);
    SAFE_RELEASE(s_conTileBuf);
    SAFE_RELEASE(s_conTileSrv);
    SAFE_RELEASE(s_conRefBuf);
    SAFE_RELEASE(s_conRefSrv);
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

