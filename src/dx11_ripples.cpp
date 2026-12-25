// ============================================================================
// DX11 图片区域水波 — jquery.ripples 算法 (MIT)
// https://github.com/sirxemic/jquery.ripples
//
// 坐标约定 (D3D 原生, 禁止混用 WebGL 底左):
//   高度场 = 图片 UV [0,1]² (与线框 / 水面 mask 同一空间)
//   屏幕像素经 ImageMap ↔ 图片 UV; 平移缩放不破坏波纹相对图片位置
// ============================================================================

#include "crt_safe.h"
#include "fov_util.h"   // (#3307) fovH 公共 util
#include "dx11_ripples.h"
#include "dx11_context.h"
#include "scene_snapshot.h" // (#2563) 共享场景快照 — 替代私有 s_sceneTex
#include "adaptive_quality.h" // 水波分辨率上限
#include "dyn_mode.h"         // (#3443) 动态模式门控(静态/节能水波仿真冻结)
#include "fx_curve_mask.h"
#include "particle_system.h"
#include "particle_ui.h"
#include "platform_time.h"
#include "viewer.h"
#include "log.h"
#include "shader_manager.h"  // shader 外部化+热重载
#include "weather_system.h"  // 海洋模式: 交互波注入半径加大 (#2100)
#include "main_dispatch.h"   // fcc::mainThreadPost (后台编译完成主线程换装)
#include "shader_build_boilerplate.h"   // #3112 五件套样板
#include "wind_state.h"      // 风状态机公共骨架 (refine3 项11)

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include <cmath>
#include <cstring>
#include <cstddef>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <vector>
#include <algorithm>
#include <climits>
#include <d3dcompiler.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern HWND g_hwnd;
extern ViewerState g_viewer;

namespace dx11ripples {
namespace {

// %TEMP%\fcc_ripple_trace.txt 仅在日志开启时写（--debug/--log/--test-all/--auto-test），
// 用于对照鼠标 vs 落点。默认不创建任何文件。
FILE* diagFile() {
    static FILE* f = nullptr;
    static bool tried = false;
    if (tried) return f;
    tried = true;
    if (!logDebugEnabled()) return nullptr; // 默认关闭: 不写任何诊断文件
    char tmp[MAX_PATH] = {};
    DWORD n = GetTempPathA(sizeof(tmp), tmp);
    if (n == 0 || n >= sizeof(tmp)) return nullptr;
    char path[MAX_PATH] = {};
    snprintf(path, sizeof(path), "%sfcc_ripple_trace.txt", tmp);
    f = fcc::fileOpen(path, "w"); // 每次进程覆盖, 方便看本轮
    if (f) {
        fprintf(f,
            "# fcc ripple coord trace\n"
            "# mouse: screen/client/dx/lastMouse\n"
            "# drop:  inputPx -> dropUV -> backPx (UV反算像素) | renderUV@mouse (采样点)\n"
            "# 若 inputPx≈backPx 且 dropUV≈renderUV 则落点数学自洽, 视觉错位在别处\n"
            "# path=%s\n", path);
        fflush(f);
        OutputDebugStringA(path);
        OutputDebugStringA("\n");
    }
    return f;
}

void diagLog(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    FILE* f = diagFile();
    if (f) {
        fputs(buf, f);
        fflush(f);
    }
    OutputDebugStringA(buf);
    dbgPrint("%s", buf);
}

// 图片显示矩形 (DX 像素) — 与 fxcurvemask / 线框 overlay 同一公式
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

// 低特效水波影响区 (屏幕像素矩形): 水面/地面 mask bbox → 4角旋转保守
// 包围 ∩ 屏幕。false = 无 mask/无效 (调用方全屏回退)。
static bool lowFxRegion(int out[4]) {
    const fxcurvemask::Slot slot =
        fxcurvemask::active(fxcurvemask::Slot::Ripple)
            ? fxcurvemask::Slot::Ripple
            : fxcurvemask::Slot::Ground;
    float uMin, vMin, uMax, vMax;
    if (!fxcurvemask::active(slot) ||
        !fxcurvemask::getBoundsUV(slot, uMin, vMin, uMax, vMax))
        return false;
    ImageXform xf = makeImageXform();
    if (!xf.ok) return false;
    float sx0 = 1e30f, sy0 = 1e30f, sx1 = -1e30f, sy1 = -1e30f;
    const float corners[4][2] = {
        {uMin, vMin}, {uMax, vMin}, {uMin, vMax}, {uMax, vMax}};
    for (int c = 0; c < 4; c++) {
        float lx = (corners[c][0] - 0.5f) * xf.dw;
        float ly = (corners[c][1] - 0.5f) * xf.dh;
        float px = xf.cx + xf.cosR * lx - xf.sinR * ly;
        float py = xf.cy + xf.sinR * lx + xf.cosR * ly;
        sx0 = (std::min)(sx0, px);
        sy0 = (std::min)(sy0, py);
        sx1 = (std::max)(sx1, px);
        sy1 = (std::max)(sy1, py);
    }
    int bx = (std::max)(0, (int)floorf(sx0));
    int by = (std::max)(0, (int)floorf(sy0));
    int ex = (std::min)((int)g_dx11.width, (int)ceilf(sx1));
    int ey = (std::min)((int)g_dx11.height, (int)ceilf(sy1));
    if (ex - bx < 1 || ey - by < 1) return false;
    out[0] = bx;
    out[1] = by;
    out[2] = ex;
    out[3] = ey;
    return true;
}

bool screenToImageUV(const ImageXform& m, float px, float py, float& u, float& v) {
    float dx = px - m.cx, dy = py - m.cy;
    float lx = m.cosR * dx + m.sinR * dy;
    float ly = -m.sinR * dx + m.cosR * dy;
    u = lx / m.dw + 0.5f;
    v = ly / m.dh + 0.5f;
    return u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f;
}

// 图片 UV → 高度场 UV: 各向异性映射, 波纹在HF纹理空间圆形传播→屏幕圆形
// 竖图(dw<dh): hu=u*aspect, hv=v (压缩U, HF用[0,aspect]×[0,1])
// 横图(dw>dh): hu=u, hv=v/aspect (压缩V, HF用[0,1]×[0,1/aspect])
// aspect=dw/dh, 始终≤1的因子乘到较短方向
void imageUVToHf(float iu, float iv, float dw, float dh, float persp,
                 float& u, float& v) {
    (void)persp;
    float asp = (std::max)(dw, 1e-4f) / (std::max)(dh, 1e-4f);
    if (asp < 1.0f) { u = iu * asp; v = iv; }
    else            { u = iu;       v = iv / asp; }
}

// 高度场/全屏 quad: UV(0,0)=左上 (= D3D 纹理 V=0)
// shader 外部化 — 源码见 res/shaders/hlsl/ripples/vs_top_left.hlsl (shaderMgr 加载+热重载)
static const char* kVSTopLeft() { return shaderMgr::getSource("hlsl/ripples/vs_top_left.hlsl", "ripples"); }
// dropUV/radiusXY 已是高度场 UV; 椭圆半径实现透视扁波 (禁止再 center*0.5+0.5)
// shader 外部化 — 源码见 res/shaders/hlsl/ripples/ps_drop.hlsl (shaderMgr 加载+热重载)
static const char* kPSDrop() { return shaderMgr::getSource("hlsl/ripples/ps_drop.hlsl", "ripples"); }
// shader 外部化 — 源码见 res/shaders/hlsl/ripples/ps_update.hlsl (shaderMgr 加载+热重载)
static const char* kPSUpdate() { return shaderMgr::getSource("hlsl/ripples/ps_update.hlsl", "ripples"); }
// 高度场 = 图片 UV; 屏幕像素 → 图片 UV 后采样/折射
// shader 外部化 — 源码见 res/shaders/hlsl/ripples/ps_render.hlsl (shaderMgr 加载+热重载)
static const char* kPSRender() { return shaderMgr::getSource("hlsl/ripples/ps_render.hlsl", "ripples"); }
// 扭曲结果缓存 blit 纯拷贝 — 源码见 res/shaders/hlsl/ripples/ps_copy.hlsl
static const char* kPSCopy() { return shaderMgr::getSource("hlsl/ripples/ps_copy.hlsl", "ripples"); }
// 风生微波斜率场烘焙 (#2419) — 源码见 res/shaders/hlsl/ripples/ps_wind.hlsl
static const char* kPSWind() { return shaderMgr::getSource("hlsl/ripples/ps_wind.hlsl", "ripples"); }
// #2514 低特效环带批处理双 PS — 源码见 res/shaders/hlsl/ripples/{ps_update,ps_drop}_batch.hlsl
// (单 quad 全幅 + PS 槽循环判定, 复用 vs_top_left 无需专用 VS/顶点流)
static const char* kVSRing()       { return shaderMgr::getSource("hlsl/ripples/vs_ring.hlsl", "ripples"); }
static const char* kPSDropBatch()  { return shaderMgr::getSource("hlsl/ripples/ps_drop_batch.hlsl", "ripples"); }
// #2514 细圈架构: 解析波形合成 PS (b0=CBWaveBatch; 几何=vs_ring, PS 无输入纹理)
static const char* kPSRingAnalytic() { return shaderMgr::getSource("hlsl/ripples/ps_ring_analytic.hlsl", "ripples"); }
struct CBDrop {
    float dropUV[2];   // 落点中心/线段起点 (高度场 UV)
    float radiusX;
    float radiusY;
    float strength;
    float segEnd[2];   // 线段终点 (高度场 UV); ==dropUV 时退化为单点
    float _pad;        // 对齐 32 字节 (8 float)
};
struct CBUpdate {
    float delta[2];
    float damp;
    float heightDamp; // 高度耗散 0.999~0.99 (占原 _pad 槽, cbuffer 布局不变)
    float absorb[2];  // (#2514#11780) 边缘吸收层(带宽HFUV,每步深度) — 原advUV槽退役#10288
};
// #2988 仿真域 mask = ps_update.hlsl 独立 b1 (未绑定即全零=整幅原语义,
// 与 b0 布局解耦 — 热重载/旧宿主组合零垃圾值风险)
struct CBUpdateMask {
    float useMask;     // 1 = mask外高度场恒零 + 岸内渐隐吸收
    float maskAspect;  // 图片 dw/dh — HF→图片UV 逆映射 (imageUVToHf 同族)
    float maskMip;     // 岸吸收带模糊级 (mask texel 域, frame()按带宽换算)
    float _padUpd;     // 补齐 16B (DX11 cbuffer 硬性16B倍数)
};
static_assert(sizeof(CBUpdateMask) == 16, "CBUpdateMask=16B");

// #2988 水波仿真域描述 (frame() 算一次, updateSim 各子步复用)
struct SimMask {
    ID3D11ShaderResourceView* srv = nullptr;   // null = 整幅原语义 (无mask/海洋)
    float aspect = 1.0f;
    float mip = 0.0f;
};
struct CBRender {
    float delta[2];
    float containerRatio[2];
    float perturbance;
    float useMask;
    float imageCenter[2];
    float imageDisp[2];
    float cosSin[2];
    float perspective; // offset 48 — 须与 HLSL cb0[3].x 一致
    float aspect;      // offset 52
    float screenSize[2]; // offset 56 — DX 背板宽高
    // 光照参数 (offset 64)
    float lightDirX;   // 光源方向 X 分量 (已在 CPU 端从 roll/pitch 计算)
    float lightDirY;   // 光源方向 Y 分量
    float lightStr;    // 光照强度 0~2
    float ambientCoef; // 环境光系数 0~2
    float ambientLum;  // 全图平均亮度 0~1
    // (#2564) x=hdrOut(1=主RT线性光: 高光感知匹配系数 2.2·pow(bg,1/2.2));
    // yz 保留 — 原 _pad[3] 槽位, 布局不变
    float hdrOut;
    float _pad2[2];
    // 风生微波 (offset 96) — 须与 ps_render.hlsl cbuffer 一致
    float windDir[2];  // 合成风向单位向量 (图片UV空间)
    float windAmp;     // 微波斜率幅值 (0=无)
    float turbAmp;     // 湍流调幅 0~2
    float windPhase;   // 波相时间累积 (帧率无关, 阵风时加速)
    float turbPhase;   // 湍流噪声演化时间
    float gustAmp;     // 阵风增强 0~1.5 (声浪)
    float edgeFade;    // 水面线框边缘融合 (#10112: 占原 _windPad 槽, 128B布局不变)
    float advUV[2];    // #10288 涟漪HF累计平流偏移 (offset 128, 消费端 -advUV 采样)
    float _pad3[2];    // 补齐 16 字节倍数 (DX11 常量缓冲硬性要求)
};
static_assert(sizeof(CBRender) == 144, "CBRender=128B+advUV#10288 (DX11 cbuffer 16B倍数)");
static_assert(offsetof(CBRender, perspective) == 48, "perspective @48");
static_assert(offsetof(CBRender, aspect) == 52, "aspect @52");
static_assert(offsetof(CBRender, screenSize) == 56, "screenSize @56");
static_assert(offsetof(CBRender, windDir) == 96, "windDir @96");

// ── #2514 低特效环形波带 CB 布局 (镜像 hlsl/vs_ring.hlsl CBRing; b1) ──
struct CBWaveBatch {
    float resF;          // 高度场边长 (texel) — 环带半径 texel 单位
    float waveCount;     // 活跃波数 (draw 顶点数 = waveCount×100)
    float pad0[2];
    struct Slot { float centerUV[2]; float rInTexel, rOutTexel;
                  float ageSec, sigmaTexel, strength, pad; } waves[64];
    // z/w=线性半径(VS几何直用); ageSec/σ(str标定)/强度 = 解析PS消费(#2514细圈)
};
static_assert(sizeof(CBWaveBatch) == 16 + 64 * 32, "CBWaveBatch = 头16B + 64×32B (池60+余量)");
static_assert(offsetof(CBWaveBatch, waves) == 16, "waves @16");
struct CBDropBatch {
    struct Slot { float dropUV[2]; float radiusX, radiusY, strength; float segEnd[2], _pad; } drops[32];
};
static_assert(sizeof(CBDropBatch) == 32 * 32, "CBDropBatch = 8float×32 (=1024)");
static_assert(sizeof(CBDropBatch::Slot) == sizeof(CBDrop), "DropSlot=CBDrop 布局一致");
struct CBFlags { int dropCount; int evtFlag; int particleField; int pad; }; // ps_drop_batch b1
static_assert(sizeof(CBFlags) == 16, "CBFlags 16B");

// #3016 粒子触水事件 GPU 展开 CB (镜像 hlsl/ripples/cs_drop_events.hlsl b0)
struct CBEvtExpand {
    float adv[2];        // HF 平流补偿
    float imgAspect;     // dw/dh
    float imgLenPx;      // max(dw,dh)
    float imgDh;         // 图片显示高 px
    float hfRes;         // 高度场分辨率
    float dropRadiusPx;
    float strengthScale;
    float persp;
    float fovV;
    float horizonV;
    float camH;
    float oceanOn;
    float oceanWorld;
    float worldOn;       // 1=高度场为世界 XZ 盒
    float boxSize;       // 世界盒边长 m
    float boxCenter[2];  // 世界盒中心 xz m
    float worldAdv[2];   // 世界盒平流累计偏移 m
    float padW[4];
};
static_assert(sizeof(CBEvtExpand) == 96, "CBEvtExpand = 24×float = 96B");

ID3D11VertexShader* s_vs = nullptr;
ID3D11PixelShader* s_psDrop = nullptr;
ID3D11PixelShader* s_psUpdate = nullptr;
ID3D11PixelShader* s_psRender = nullptr;
ID3D11PixelShader* s_psWind = nullptr;   // #2419 风微波烘焙 pass
ID3D11PixelShader* s_psShift = nullptr;  // 世界盒平流 rebase 平移
ID3D11Buffer* s_cbShift = nullptr;
ID3D11Buffer* s_cb = nullptr;
ID3D11Buffer* s_cbUpdMask = nullptr;   // #2988 ps_update b1 (仿真域mask, 16B)
ID3D11SamplerState* s_samp = nullptr;
ID3D11SamplerState* s_sampMask = nullptr;
ID3D11SamplerState* s_sampWrap = nullptr;   // #10288 海洋模式模拟域环绕 (与消费域WRAP统一)
ID3D11RasterizerState* s_rs = nullptr;
ID3D11DepthStencilState* s_dss = nullptr;
ID3D11BlendState* s_bsOpaque = nullptr;

ID3D11Texture2D* s_heightTex[2] = {};
ID3D11RenderTargetView* s_heightRtv[2] = {};
ID3D11ShaderResourceView* s_heightSrv[2] = {};
ID3D11Texture2D* s_heightStaging = nullptr;
bool s_particleField = false; // 海洋 RG=常规波高/速度，BA=粒子波高/速度
int s_write = 0, s_read = 1;
int s_res = 256;
int s_dropDiagLeft = 0; // 前 N 次落点做 GPU 峰值回读 (#2316 风主令#10899: 调试回读默认关, 诊断时 env/调试开启)
// #10288 涟漪HF平流累计偏移 (HF UV, [0,1)回卷): 内容不动, 消费端 -offset
// 采样 / 注入端 +offset 回写 (半拉格朗日逐步重采样=沿流向累积低通扩散
// → 环沿流向抹平"波纹残缺"根修)
float s_advAccum[2] = {0.0f, 0.0f};
// 海洋3D 世界 XZ 交互波盒 (HPWater FluidDynamics box)
bool s_worldOn = false;
float s_boxC[2] = {0.0f, 0.0f};
float s_boxSize = 0.0f;
float s_worldAdv[2] = {0.0f, 0.0f};

// ── 水波高度场分辨率选择 ──────────────────────────────────────────────
// 返回当前帧应使用的高度场边长, 并输出 speedComp(波速补偿因子)。
//
// 档位策略:
//   aq cap>0 (低/中/自动降级): 保持原 256/512/1024 离散档 (cap 语义不变);
//   aq cap==0 (特效级别=高 / 自动全开): res = 1:1 显示像素对齐 —
//     高度场每 texel 恰好覆盖 1 个显示像素, 折射细节锐利不再模糊。
//
// 波速补偿:
//   updateSim 传播速度 ≈1 texel/步, 屏幕视觉波速 = texel/步 × L/res。
//   换档时若不补偿, 波纹视觉速度随档位突变 (升档变慢/降档变快)。
//   speedComp = res/heuristicRes: 与 cap 降档的 cap/heuristicRes 同一数学。
// s_lowMode 定义在低特效全局块; pickRes 需提前判定低档全分辨率路径
extern bool s_lowMode;

int pickRes(float L, float radiusPx, float& speedComp, int overrideRes = 0) {
    speedComp = 1.0f;
    int heuristicRes;
    if (overrideRes > 256) {
        heuristicRes = overrideRes; // 外部显式指定 (当前无调用方, 保留兼容)
    } else {
        // 双准则: need=涟漪采样质量(L*7/radius), needPx=像素密度(L/4, 4px/texel)
        float need = L * 7.0f / (std::max)(radiusPx, 0.5f);
        float needPx = L / 4.0f;
        float needMax = (std::max)(need, needPx);
        heuristicRes = 256;
        if (needMax >= 800.0f) heuristicRes = 1024;
        else if (needMax >= 400.0f) heuristicRes = 512;
    }
    int res;
    int cap = aq::rippleResCap();
    // 弱GPU/低中档: cap 语义不变 (res≤cap 的离散档); 低特效按风主令(#11463)
    // 走全分辨率 (1:1 档, 配合 psUpdate/psDrop 波区 scissor 控制成本)。
    // (#2532) WARP 例外: 软件光栅上 1:1 档(1080p≈1920²)波盘≈3.2M texel×
    // 8tap×60Hz → 执行帧数百 ms = 仿真墙钟爬行(10~50 步/s), 波池记账
    // 与实际场脱纲; 低档回 cap 离散档(512): 波盘成本降 14×+, 屏幕波速
    // 不变(speedComp 补偿), 步数记账(同 #2532)保证任意帧率下零鬼影。
    if (cap > 0 && (!s_lowMode || dx11IsBasicRenderDriver())) {
        res = (std::min)(heuristicRes, cap);
    } else {
        // 特效级别=高: 1:1 显示像素对齐 (量化64)
        // (#3074 修复) 旧代码此块内重新声明 `int res;` 遮蔽外层 — 高档
        // (cap==0) 路径全部计算落在局部变量上, 外层 res 未初始化 → return
        // 垃圾值(实测0) → ensureHeight(max(64,0))=64档 = "大块方块硬边界
        // +minRadiusUV=2/64 强制104px巨坑"根因。删局部声明直用外层 res。
        res = (int)(L + 0.5f);
        res = (std::max)(256, (std::min)(4096, res));   // 下限=原最低档; 4096=4K 1:1
        // (#15731 风主令) 恢复前天(12-05 #3024)分辨率语义: #3082 的 2048
        // 封顶在风主屏上把 1:1 档压到半分辨率 = "2D交互波过于细微"根因;
        // 波质量优先, 大图模拟带宽由波源池限流自适应承担。
        res = (res + 63) & ~63;                          // 向上量化到 64 的倍数
        // 迟滞+稳定重对齐: 拖拽/缩放连续改变 L, 每次跨 64 边界都重建
        // (destroyHeight 清波纹+新建纹理)会闪烁卡顿 → 手势期间差异 <6.25% 保持现档;
        // L 稳定 1.5s 后允许精确重建, 回到严格 1:1 (texel/pixel 偏差归零)
        static double s_LHoldT = 0.0;
        static float s_LHoldVal = -1.0f;
        double nowT = platformGetTime();
        if (s_LHoldVal < 0.0f || std::fabs(L - s_LHoldVal) > 0.5f) {
            s_LHoldVal = L;
            s_LHoldT = nowT;
        }
        const bool LStable = (nowT - s_LHoldT) > 1.5;
        if (s_res >= 64 && !LStable &&
            std::abs(res - s_res) * 16 <= s_res)
            res = s_res;
    }
    // 统一补偿: 传播速度≈1 texel/步, 屏幕 speed ∝ waveSpeed×L/res;
    // res≠启发式档时按 res/heuristicRes 缩放, 换档视觉波速不变
    if (res != heuristicRes)
        speedComp = (float)res / (float)heuristicRes;
    return res;
}

// 海洋水体模式: 高度场分辨率封顶 1024 (#9745 十四轮b)。
// 海洋模式下高度场只驱动 ps_ocean interactionRipple 法线采样 (渲染抑制,
// 无折射扭曲 pass), 1024 texel≈2px 已含交互环全部中频 (2texel 对称差分
// 即按 1024 档设计); 而 #9745 波速对齐要求 s_waveSpeed∝res (texel/步),
// 1:1 档(~L)比 1024 多 2×+ 子步通行费 — 封顶后典型对齐速度 ~5.4 子步
// (1:1 档要 ~11), 带宽省 4×+。非海洋路径不受影响 (字节等效)。
int oceanResCap(int res) {
    // #2429续5 风主令(#11463): 低特效 2D 水波必须全分辨率 — 1024 封顶在
    // 1080p/4K 下高度场 texel 明显粗于显示像素, 波环放大插值 = "模糊得像狗屎"。
    // 低档成本由波数≤32 + 波区 scissor(union) + 子步上限3 控制, 与固传带宽无关,
    // 故豁免封顶; 中高档保持 1024 (海洋波速对齐档位设计)。
    if (s_lowMode) return res;
    if (weather::params().oceanEnabled && res > 1024) return 1024;
    return res;
}

// 场景快照 (扭曲 pass t0) — (#2563) 私有 s_sceneTex 族已删, 共享 scenesnap
// (s_dispTex 扭曲结果缓存保留: 跳帧节流防闪烁专用)
// 扭曲结果缓存 — 跳帧(水波帧节流)时 blit 上次扭曲画面回 RT,
// 消除"扭曲/干净画面交替闪烁" (水波是不透明替换写回, 直接跳帧=闪烁)。
ID3D11Texture2D* s_dispTex = nullptr;
DXGI_FORMAT s_dispFmt = DXGI_FORMAT_B8G8R8A8_UNORM;   // (#2564) 跟源格式
ID3D11ShaderResourceView* s_dispSrv = nullptr;
ID3D11PixelShader* s_psCopy = nullptr;   // ripples/ps_copy.hlsl 纯拷贝
int s_dispW = 0, s_dispH = 0;
bool s_dispValid = false;
// (#3024) disp 缓存对应视图 {cx,cy,dw,dh,cosR,sinR}: 跳帧 blitDispFrame 铺回的
// 画面属于该视图 — 视图(缩放/平移/旋转动画)已变化时铺回=旧视图整屏盖回本帧
// 新画面(滚轮缩放图片外围残留根因), frame() 节流段比对变化即强制执行帧
float s_dispView[6] = {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
bool s_dispViewValid = false;

// ── 风生微波烘焙纹理 (#2419) ──────────────────────────────────────────
// 风微波(28~343 周期/UV)无法进高度场(Nyquist 256~512), 旧版在 ps_render 每
// 屏幕像素程序化 (~72 hash + 8 sin) = 全屏 ALU 大头; 场在像素/帧间高度连续
// → 烘焙到 RG16F (图片UV域 1:1), 渲染层 1-tap 采样。1024² 对最高波数
// Nyquist 安全; 30Hz 重烘 (波相 spd≤6.5rad/s → 步进 0.22rad 平滑)。
// ALU: 全屏px×120Hz → 1024²×30Hz (1080p 降~8×, 4K ~30×; 低档活水必然
// 开风微波, 弱机收益最大)。
constexpr int kWindBakeRes = 1024;
ID3D11Texture2D* s_windTex = nullptr;
ID3D11RenderTargetView* s_windRtv = nullptr;
ID3D11ShaderResourceView* s_windSrv = nullptr;
double s_windBakeLastT = -1.0;   // 上次烘焙时刻 (30Hz 节流)
// [#2518诊断] 烘焙 pass 实际执行/跳过计数
int s_bakeExecCount = 0;

float s_prevX = -1, s_prevY = -1;
bool s_prevDown = false;
bool s_inited = false;
int s_shaderGen = -1;  // 绑定 shaderMgr::version() 热重载代数
static constexpr int kShaderGen = 32;  // 已被 shaderMgr 版本取代

// 落点基准 — 图片 UV 空间 (轨迹平滑/跳变检测由 mousesample 统一处理)
float s_dropU = -1, s_dropV = -1;

struct PendingDrop {
    float u, v, radiusPx, strength;
    int maskSlot; // (int)fxcurvemask::Slot; 采样时的 mask, 用于落点复核
    double triggerTime = 0.0; // 绝对时间戳: 到此时刻才触发 (0=立即)
    bool skipPerspFade = false; // 声场模式: 跳过透视高度衰减
    bool sound = false; // (#2514) 声场事件 (injectDropAt=精确注入): 独立准入通道
};
std::vector<PendingDrop> s_pendingDrops;

double s_simAccum = 0.0;
double s_simLastTime = 0.0;
float s_subStepFrac = 0.0f; // waveSpeed>1 子步分数累加 (时间平均精确控速)
static constexpr double kSimHz = 60.0;
static constexpr double kSimDt = 1.0 / kSimHz;
// #3103 高特效仿真域 union scissor: 独立波圆 tracker (不 reject drop, 无准入),
// 每帧算活跃波圆 union bbox 传给 updateSim — bbox 外场恒平(无波=本来无效果)=
// 质量无损, bbox 内全分辨率保真+波速不变。波衰减到不可见后忽略; 全空→跳过仿真。
struct ScissorWave { float hu, hv, r0; long long step0; };  // r0<=0=空槽
static ScissorWave s_scWaves[256] = {};   // ring: 满则覆盖最老(已衰减不可见)
static int s_scHead = 0;
static int s_lastSubSteps = 0;            // 诊断: 本执行帧实际子步数
static constexpr float kMoveStrength = 0.14f;  // hover=点击同强度 (风主九轮再指示;
                                               // 白带已由雨沫门槛0.16根治, 波谷不触发白沫)
static constexpr float kClickStrength = 0.14f;

// ── #2429 低特效: 波源节流 + 闲置旁路 + 区域化仿真 ──
struct LowWave {                     // 活跃波圆 (高度场域空间)
    double t;                        // 注入时刻 (墙钟: 诊断/闲置参考)
    long long step0;                 // (#2532) 注入时仿真步计数 — 池记账基准
    float hu, hv, r0;                // 域中心 / 初始σ(texel); hu<0=注入帧待填
    float strength;                  // (#2514) 注入强度 (节流/优先比较用)
    bool interact;                   // 交互波(move/click) — 准入优先级标记
    bool sound;                      // (#2514) 声场波 — 独立配额/驱逐通道
};
bool s_lowMode = false;          // 本帧 aq 低档
double s_lowEnterT = -1.0;       // (#2511) 本次进入低档时刻 (遗留场衰减宽限)
long long s_lowEnterStep = 0;    // (#2532) 本次进入低档时仿真步数 (宽限收口)
double s_lowLastInjectT = 0.0;   // 最后一次注入时刻
double s_lowLastMoveT = 0.0;      // 上次 move 注入 (4Hz 基准)
LowWave s_lowPool[64];           // 活跃波环形池 (寿命=kLowVisSteps 仿真步)
int s_lowPoolHead = 0, s_lowPoolN = 0;
bool s_lowIdle = false;          // 闲置旁路中
bool s_lowHadInject = false;     // 启动以来有过注入
long long s_simSteps = 0;        // (#2532) 已执行仿真基础步数: 1步=波前 ws texel+全场 hd 一次
static constexpr double kLowMoveMinDt = 0.25;    // move 注入最小间隔 (4Hz)
// (#2511 跳变消失根修) 波池寿命 = 单波自然衰减到渲染不可见:
// (#2532) 改仿真步记账 — 逐出判据 ageSteps ≥ kLowVisSteps (264步,
// hd=0.9722 钳点 → 0.06% ≈ 视觉零), 任何执行帧率下逐出零残留;
// 墙钟窗口(3s)仅保留为宽限收口的墙钟分量 — 慢机(WARP)3s 墙钟内步数
// 不足时波仍可见, 只按墙钟逐出=可见波冻结鬼影 (win10 实证)。
static constexpr double kLowPoolWindow = 3.0;    // 宽限墙钟分量 (逐出已改步数)
static constexpr double kLowIdleAfterSec = 3.5;  // 最后注入后旁路延时
static constexpr double kLowExecHz = 30.0;       // 活跃期执行帧上限
// (#2514 风主令) 池上限 60 (数组槽 64), 鼠标预留 12: 非鼠标波(环境+声场)
// 上限 48 = 环境池占用硬顶 (密度控制器), 鼠标波随时可进 (60-48=12 余量)
static constexpr int kLowPoolMax = 60;
static constexpr int kLowMouseReserve = 12;
static constexpr int kLowEnvMax = kLowPoolMax - kLowMouseReserve;   // 48
// (#2514) 环境+声场准入 = 纯池占用限流 (kLowEnvMax=48 硬顶): 音乐 bins 簇发
// (鼓点瞬间 5-10 impact 同帧) 在任何正粒度令牌下每簇只放 1 波 = 放行率 8/s
// → 池 25 波, 高档同簇全放 84 波 = 密度差 3.4 倍 (风主"低档波数远远不到60"
// 根因)。簇内全放 → 池自然填满 48, FIFO 同率进出无呼吸 (池满拒绝+3s寿命淘汰)

// #2527 注入链路统计 (永久诊断, /rpc/ripples/stats)
static long s_stTry = 0, s_stPass = 0, s_stEnvFull = 0, s_stPoolFull = 0,
            s_stOceanRej = 0, s_stInjQ = 0, s_stMaskDrop = 0;
static double s_stWinT = 0.0;
static long s_stWinTry = 0, s_stWinPass = 0, s_stWinInjQ = 0;


float s_perspective = 0.0f;
float s_waveSpeed = 1.0f;

// ── #2514 低特效加速资源 (可选: 未就绪=各pass回退原路径) ──
// 环形波带路径: vs_ring 程序化 48段环带strip (无VB) + PS 复用 ps_update —
// 光栅器只对每波环带内像素产生 PS 调用 = "环形=像素更新范围本身"。
// 多波环带重叠区传播幂等 (同一 read SRV 确定性函数重复写同值 = 冗余无害),
// 跨缝=视口几何裁剪 (无需 wrap 判定); PS 侧无"域外写回" = 无 quad 间覆盖。
// drop 批合并: 单 quad 全幅 + 32槽 SDF 判定 (与逐 drop 路径字节等效)。
ID3D11VertexShader* s_vsRing = nullptr;
ID3D11PixelShader* s_psDropBatch = nullptr;
ID3D11PixelShader* s_psRingAnalytic = nullptr;  // #2514 解析波形合成(细圈架构核心)
ID3D11Buffer* s_cbWaveBatch = nullptr;   // vs_ring b1 (环带参数, Dynamic sizeof(CBWaveBatch)=2064B)
ID3D11Buffer* s_cbDropBatch = nullptr;   // b0 (drop batch, Dynamic 1024B)
ID3D11Buffer* s_cbFlags = nullptr;       // b1 (drop batch: dropCount, Dynamic 16B)
bool s_batchResOk = false;               // 加速资源齐备 (adoptShaders 末评估)
// psDrop CPU 镜像 (执行帧 updateSim 前 flush 单 quad; 注入顺序=槽顺序 —
// 叠加数学可交换, ps_drop_batch.hlsl 逐槽判定, 与 swap 链 ≤1 pass 差视觉无感)
CBDropBatch s_batchDropsCpu;
int s_batchDropN = 0;
// ── #3016 粒子触水事件纯GPU注入 (器物/3D模型浮力 → 水面交互波, 免回读) ──
ID3D11ComputeShader* s_csDropEvents = nullptr;
ID3D11Buffer* s_cbEvtExpand = nullptr;              // cs b0 (Dynamic 64B)
ID3D11Buffer* s_evtDropsBuf = nullptr;              // float4[256]: 中心UV、波幅、逆宽度
ID3D11ShaderResourceView* s_evtDropsSrv = nullptr;
ID3D11UnorderedAccessView* s_evtDropsUav = nullptr;
ID3D11Buffer* s_evtCntBuf = nullptr;                // Structured int[4] UAV+SRV
ID3D11Buffer* s_evtCntStaging = nullptr;           // 调试回读事件落点数
ID3D11ShaderResourceView* s_evtCntSrv = nullptr;
ID3D11UnorderedAccessView* s_evtCntUav = nullptr;
bool s_evtResOk = false;                            // 事件展开资源齐备
ID3D11ShaderResourceView* s_evtInSrv = nullptr;     // 粒子 waterEvents SRV (main 每帧注入)
WaterEvtPolicy s_evtPolicy;
bool s_evtPending = false;                          // 本帧待展开 (清零于 flush)
long s_evtFrames = 0;                               // 已展开帧数 (诊断: 纯GPU链活体自证)
long long s_evtLastStep = -1000000000LL;            // #3375 最近GPU粒子触水事件展开的仿真步 (初值极旧=无事件)。GPU落点不登记s_scWaves, 海洋闲置旁路以此步龄判定残波是否已衰减

// #3016 注入批门 — 资源齐备即「CPU批 + GPU事件」单次全幅 draw。旧门
// (batchGateCommon) 排除海洋档 ⇒ 海洋每落点一次全屏 RG32F pass(叶2+器4=6/帧)
// = 器物浮力交互波性能低下主体; 批合并与逐 drop swap 链数学逐字等效
// (ps_drop_batch.hlsl), 全幅单 quad 输出 ping-pong 协议不变。
static bool batchInjectOk() { return s_batchResOk && s_heightTex[0] != nullptr; }
// (#2514 风主令#11787) 渲染strip pass 状态 — s_anBatch=执行帧细圈批 (render段头填,
// applyRender消费, pad0[0]=投影模式flag); s_lastRingBox=上执行帧细圈屏幕bbox
// (跳帧blit铺回区域; 区域外=本帧干净画面)
CBWaveBatch s_anBatch;
int s_anN = 0;
int s_lastRingBox[4] = { 0, 0, 0, 0 };
bool s_lastRingValid = false;
static constexpr int kLowVisSteps = 264;   // 折射可见期步数标定 #2511 (风主实测:
// 最强链 hd0.9755 ~264步@60Hz; 低档钳 hd~0.972→234步<264 保守) — rInner=
// max(0, rOuter − ws×此值) = 环带内边界; 年轻波 rInner=0 → 与全幅路径字节等效
static bool batchGateCommon() {
    if (!s_lowMode || !s_batchResOk || weather::params().oceanEnabled) return false;
    // (#2511 同根) 入档宽限期: 高档遗留场不在池内 — 区域化只扫池 → 遗留波
    // 出生即冻结跳变; 宽限内走原全幅路径 (遗留场沿 hd 曲线自然衰减)。
    // (#2532) 双条件收口: 墙钟 3s 且 仿真步 ≥kLowVisSteps — 慢机(WARP)
    // 3s 墙钟内步数不足时遗留波仍可见, 只按墙钟收口会冻结可见残场
    if (s_lowEnterT > 0.0 &&
        ((platformGetTime() - s_lowEnterT) < kLowPoolWindow ||
         (s_simSteps - s_lowEnterStep) < kLowVisSteps))
        return false;
    return true;
}
// (#2514) 低档加速门 — 环形波带(updateSim) 与 drop 批合并 共用
static bool batchDropGate() { return batchGateCommon(); }
// (#2514) 细圈解析架构总开关 — false=禁用解析仿真/渲染strip, 低档回退
// #2511 稳定架构 (环带 strip 传播 + 全屏 quad 渲染, 视觉与原版一致, -74%实测)。
// 禁用原因(#2514 风主实测否决): 解析波形=CALIB占位曲线(未标定) → 渲染出
// 无透视正圆硬边界丑圈, 与原版视觉完全不符; 待单击密集观测重拟 CALIB 固化
// 且投影各向异性验证后重新评估启用
static const bool kRingAnalyticEnable = false;
// (#2514 风主令#11787) 渲染strip门控 — 与批处理门同门。数学: 平坦像素(HF=0)ps_render
// 恒等输出 (低档windAmp=0→offset=0→specular=0→warped=plain→lerp恒等; mask边缘带m<1
// 同路径) → 渲染段只对细圈像素跑ps_render = 逐像素等价原版全屏, 零视觉差异
static bool analyticRenderGate() {
    return kRingAnalyticEnable && s_lowMode && batchGateCommon() && s_psRingAnalytic;
}

// ── 风生微波状态 ── (公共骨架 windstate; τ 域配置=全默认: 风向 τ=2.0
//    水面是大积分器, 方向秒级缓漂读作自然风向渐变)
constexpr windstate::Params kWindRip = {};
windstate::State s_wind;
float s_turbPhase = 0.0f;   // 湍流噪声演化时间 (ripples 域特有, 不入公共骨架)

// GL折射桥: 风生微波参数缓存 (applyRender每帧更新; getWindParams读取)
// + 落点转发钩子 (dropSegAtImageUV末尾调用 → main_dx11设置的GL队列函数)
WindParamsGL g_windGl;
GlDropForwardFn s_glForwardFn = nullptr;

// ── 软重置状态 ──
// 切歌等场景: 临时强制 damp 衰减以快速消散水波高度场
bool s_softResetActive = false;
double s_softResetDeadline = 0.0;   // 平台时间戳: 超过则停止
float s_softResetDamp = 0.92f;      // 软重置期间使用的 damp 值

// ── 渲染抑制 (海洋水体模式): 仅仿真, 渲染由 dx11ocean 接管 ──
bool s_renderSuppressed = false;

// 与 common/ripple_projection.hlsl 同式：网格逆投影后按俯角校正横向采样。
bool imageUVToRippleXZ(float iu, float iv, float dw, float dh,
                       float& x, float& z) {
    const float k = 2.0f * tanf(s_evtPolicy.fovV * 0.5f);
    const float asp = (std::max)(dw, 1e-4f) / (std::max)(dh, 1e-4f);
    const float tanYaw = (iu - 0.5f) * k * (std::max)(asp, 1e-4f);
    const float slope = (iv - s_evtPolicy.horizonV) * k;
    if (slope <= 0.001f) return false;
    const float h = s_evtPolicy.camH;
    const float range = (std::min)(h / slope, 1600.0f / sqrtf(1.0f + slope * slope));
    z = range / sqrtf(1.0f + tanYaw * tanYaw);
    x = tanYaw * z * (range / sqrtf(range * range + h * h));
    return true;
}

void worldXZToRippleUV(float x, float z, float& u, float& v) {
    const float inv = 1.0f / (std::max)(s_boxSize, 1e-3f);
    u = (x - s_worldAdv[0] - s_boxC[0]) * inv + 0.5f;
    v = (z - s_worldAdv[1] - s_boxC[1]) * inv + 0.5f;
}

// 线段裁进高度场 [0,1]²; 整段在盒外返回 false
bool clipRippleSeg01(float& u0, float& v0, float& u1, float& v1) {
    const float du = u1 - u0, dv = v1 - v0;
    float t0 = 0.0f, t1 = 1.0f;
    auto clip = [&](float p, float q) -> bool {
        if (std::fabs(p) < 1e-8f) return q >= 0.0f;
        const float r = q / p;
        if (p < 0.0f) {
            if (r > t1) return false;
            if (r > t0) t0 = r;
        } else {
            if (r < t0) return false;
            if (r < t1) t1 = r;
        }
        return true;
    };
    if (!clip(-du, u0) || !clip(du, 1.0f - u0) ||
        !clip(-dv, v0) || !clip(dv, 1.0f - v0))
        return false;
    if (t1 < t0) return false;
    const float nu0 = u0 + t0 * du, nv0 = v0 + t0 * dv;
    const float nu1 = u0 + t1 * du, nv1 = v0 + t1 * dv;
    u0 = nu0; v0 = nv0; u1 = nu1; v1 = nv1;
    return true;
}

void updateWorldBox() {
    const bool want = weather::params().oceanEnabled && s_renderSuppressed;
    if (!want) {
        if (s_worldOn) {
            s_worldOn = false;
            s_boxSize = 0.0f;
            s_worldAdv[0] = s_worldAdv[1] = 0.0f;
        }
        return;
    }
    const float camH = (std::max)(weather::params().camHeight,
                                  weather::Params::kCamHeightMin);
    float size = camH * 10.0f;
    if (size < 96.0f) size = 96.0f;
    if (size > 320.0f) size = 320.0f;
    const float cx = 0.0f;
    const float cz = size * 0.35f;   // 盒心前移, 覆盖相机前方可见水面
    if (!s_worldOn || std::fabs(size - s_boxSize) > 1.0f) {
        s_worldAdv[0] = s_worldAdv[1] = 0.0f;
        if (s_heightRtv[0] && g_dx11.context) {
            float z4[4] = {0, 0, 0, 0};
            g_dx11.context->ClearRenderTargetView(s_heightRtv[0], z4);
            g_dx11.context->ClearRenderTargetView(s_heightRtv[1], z4);
        }
    }
    s_worldOn = true;
    s_boxC[0] = cx;
    s_boxC[1] = cz;
    s_boxSize = size;
}

// (#2349) compilePS已随bg Create*违规修复移除(全部编译走blob并行路径)

void releaseShaders() {
    SAFE_RELEASE(s_psRender);
    SAFE_RELEASE(s_psUpdate);
    SAFE_RELEASE(s_psDrop);
    SAFE_RELEASE(s_psCopy);   // 缓存 blit 纯拷贝
    SAFE_RELEASE(s_psWind);   // #2419 风微波烘焙
    SAFE_RELEASE(s_psShift);
    SAFE_RELEASE(s_cbShift);
    SAFE_RELEASE(s_vs);
    // #2514 批处理双 PS+附属 CB (热重载后由 adoptShaders 从新 blob 重建)
    SAFE_RELEASE(s_vsRing);
    SAFE_RELEASE(s_psDropBatch);
    SAFE_RELEASE(s_psRingAnalytic);   // #2514 细圈解析PS
    SAFE_RELEASE(s_cbWaveBatch);
    SAFE_RELEASE(s_cbDropBatch);
    SAFE_RELEASE(s_cbFlags);
    s_batchResOk = false;
    // #3016 事件展开 CS/缓冲 (热重载后由 adoptShaders 重建)
    SAFE_RELEASE(s_csDropEvents);
    SAFE_RELEASE(s_cbEvtExpand);
    SAFE_RELEASE(s_evtDropsSrv);
    SAFE_RELEASE(s_evtDropsUav);
    SAFE_RELEASE(s_evtDropsBuf);
    SAFE_RELEASE(s_evtCntSrv);
    SAFE_RELEASE(s_evtCntUav);
    SAFE_RELEASE(s_evtCntBuf);
    SAFE_RELEASE(s_evtCntStaging);
    s_evtResOk = false;
    s_evtInSrv = nullptr;
    s_evtPending = false;
    SAFE_RELEASE(s_cb);
    SAFE_RELEASE(s_cbUpdMask);   // #2988 ps_update b1 (adoptShaders 重建)
    SAFE_RELEASE(s_sampMask);
    SAFE_RELEASE(s_sampWrap);
    SAFE_RELEASE(s_samp);
    SAFE_RELEASE(s_rs);
    SAFE_RELEASE(s_dss);
    SAFE_RELEASE(s_bsOpaque);
    s_inited = false;
}

int precompileShadersImpl() {
    // (#2424) 组内并行: 串行收集任务→并行编译。源码经 getSourceCopy 锁内
    // 拷贝 — getSource 裸指针跨调用可被并发热重载(std::move 重载)悬挂
    // (gen 期 lua worker 同活, 实测 ripples 组 strlen 崩溃)。标签=rel 路径。
    struct Item { const char* rel; const char* target; };
    static const Item items[] = {
        {"hlsl/ripples/vs_top_left.hlsl", "vs_5_0"},
        {"hlsl/ripples/ps_drop.hlsl", "ps_5_0"},
        {"hlsl/ripples/ps_update.hlsl", "ps_5_0"},
        {"hlsl/ripples/ps_render.hlsl", "ps_5_0"},
        // (#2235) ps_copy=跳帧扭曲缓存blit — ensureShaders五件套之一,
        // gen漏编则水波节流首帧现场编译(首跑冷编残留项, 同键补齐)
        {"hlsl/ripples/ps_copy.hlsl", "ps_5_0"},
        // (#2419) ps_wind=风微波烘焙 — 六件套之一
        {"hlsl/ripples/ps_wind.hlsl", "ps_5_0"},
        // (#2514) 低特效加速 — 可选资源 (缺失=回退原路径):
        // vs_ring=环形波带VS(PS复用ps_update); ps_drop_batch=批注入合并
        {"hlsl/ripples/vs_ring.hlsl", "vs_5_0"},
        {"hlsl/ripples/ps_drop_batch.hlsl", "ps_5_0"},
        {"hlsl/ripples/ps_ring_analytic.hlsl", "ps_5_0"},
        // (#3016) 粒子触水事件 GPU 展开 CS (器物/3D模型浮力→水面交互波纯GPU)
        {"hlsl/ripples/cs_drop_events.hlsl", "cs_5_0"},
        {"hlsl/ripples/ps_shift.hlsl", "ps_5_0"},
    };
    std::vector<Dx11ShTask> tasks;
    tasks.reserve(8);
    for (const auto& it : items) {
        Dx11ShTask t;
        if (!shaderMgr::getSourceCopy(it.rel, "ripples", t.src)) continue;
        t.entry = "main";
        t.target = it.target;
        t.label = it.rel;
        tasks.push_back(std::move(t));
    }
    return dx11PrecompileTasksParallel(tasks);
}

bool ensureShaders() {
    // #10138 热重载查询化: 主线程不做 D3DCompile(冷编译/报错重试曾是UI
    // 卡死根因)。有可用shader→继续渲染(后台重建期间旧版继续出图);
    // 无→派发后台首编, 完成前跳过水波pass。
    if (s_vs && s_psRender && s_psDrop && s_psUpdate && s_psCopy && s_psWind &&
        s_inited)
        return true;
    kickBgCompile();
    return false;
}

void destroyHeight() {
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(s_heightSrv[i]);
        SAFE_RELEASE(s_heightRtv[i]);
        SAFE_RELEASE(s_heightTex[i]);
    }
    SAFE_RELEASE(s_heightStaging);
}

// (#3024) 前置声明(定义于下方, 默认参数在彼处): ensureHeight 换档重采样复用
void drawQuadTo(ID3D11RenderTargetView* rtv, int vpW, int vpH,
                ID3D11PixelShader* ps,
                ID3D11ShaderResourceView* srv0,
                ID3D11ShaderResourceView* srv1,
                ID3D11ShaderResourceView* srv2,
                ID3D11ShaderResourceView* srv3,
                const void* cbData, size_t cbSize,
                ID3D11SamplerState* samp0Override,
                const D3D11_RECT* scissor);

bool ensureHeight(int res) {
    const bool sameDomain = s_particleField == s_worldOn;
    if (s_heightTex[0] && s_heightTex[1] && s_res == res && sameDomain) return true;
    // 只有世界波盒需要第二组波方程；2D 大图仍用双通道。
    s_particleField = s_worldOn;
    const DXGI_FORMAT format = s_particleField ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                               : DXGI_FORMAT_R16G16_FLOAT;
    // (#3024) 换分辨率重采样保留高度场: 滚轮缩放连续改变 L → pickRes 换档
    // (1:1 档每跨 64 边界; 迟滞 6.25% 不抵典型缩放步长) → 旧版 destroyHeight
    // 重建 = 高度场清零, 每个缩放步长把全部波纹抹掉 = "涟漪特效失效"根因。
    // 高度场是图片 UV 域的连续场 (texel→UV 映射与 res 无关), ping-pong 双缓冲
    // 按角色 (read=最新态/write=上一步态) 逐个 bilinear 重采样到新分辨率,
    // 波形/相位全保留; 预热路径(shader 未换装)无波纹可保, 回退清零原语义。
    ID3D11Texture2D* keepTex[2] = {s_heightTex[0], s_heightTex[1]};
    ID3D11ShaderResourceView* keepSrv[2] = {s_heightSrv[0], s_heightSrv[1]};
    ID3D11RenderTargetView* keepRtv[2] = {s_heightRtv[0], s_heightRtv[1]};
    const int oldWrite = s_write, oldRead = s_read;
    s_heightTex[0] = s_heightTex[1] = nullptr;
    s_heightSrv[0] = s_heightSrv[1] = nullptr;
    s_heightRtv[0] = s_heightRtv[1] = nullptr;
    s_res = res;
    for (int i = 0; i < 2; i++) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = (UINT)res;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_heightTex[i]))) break;
        g_dx11.device->CreateRenderTargetView(s_heightTex[i], nullptr, &s_heightRtv[i]);
        g_dx11.device->CreateShaderResourceView(s_heightTex[i], nullptr, &s_heightSrv[i]);
        float clear[4] = {0, 0, 0, 0};
        g_dx11.context->ClearRenderTargetView(s_heightRtv[i], clear);
    }
    {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = td.Height = (UINT)res;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        SAFE_RELEASE(s_heightStaging);
        g_dx11.device->CreateTexture2D(&td, nullptr, &s_heightStaging);
    }
    s_write = 0;
    s_read = 1;
    // 跨域必须清场：RG 的缺省 alpha=1 不是粒子垂直速度。
    if (sameDomain && keepTex[0] && keepTex[1] && s_heightTex[0] && s_heightTex[1] &&
        s_vs && s_psCopy && s_inited) {
        drawQuadTo(s_heightRtv[1], res, res, s_psCopy, keepSrv[oldRead],
                   nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr);
        drawQuadTo(s_heightRtv[0], res, res, s_psCopy, keepSrv[oldWrite],
                   nullptr, nullptr, nullptr, nullptr, 0, nullptr, nullptr);
    }
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(keepSrv[i]);
        SAFE_RELEASE(keepRtv[i]);
        SAFE_RELEASE(keepTex[i]);
    }
    return s_heightRtv[0] && s_heightSrv[0] && s_heightRtv[1] && s_heightSrv[1];
}

// 回读高度场峰值 → 屏幕像素, 验证 GPU 落点是否跟鼠标一致
// 粒子波高以米存储，需要保留半精度次正规数。
static float rippleH2F(unsigned short h) {
    unsigned s = (unsigned)(h >> 15) << 31;
    unsigned e = (h >> 10) & 0x1F;
    unsigned m = h & 0x3FF;
    unsigned f;
    if (e == 0) return (s ? -(float)m : (float)m) / 16777216.0f;
    else if (e == 31) f = 0x7F800000 | (m << 13);   // inf/nan
    else f = ((e + 112) << 23) | (m << 13);         // 规格数
    f |= s;
    float out;
    memcpy(&out, &f, 4);
    return out;
}
void logGpuPeak(float expectX, float expectY, float elW, float elH, float expectU, float expectV) {
    if (!s_heightStaging || !s_heightTex[s_read]) return;
    g_dx11.context->CopyResource(s_heightStaging, s_heightTex[s_read]);
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(g_dx11.context->Map(s_heightStaging, 0, D3D11_MAP_READ, 0, &mapped))) return;
    int bestX = 0, bestY = 0;
    float best = -1e30f;
    float particlePeak = 0.0f;
    const int stride = s_particleField ? 4 : 2;
    for (int y = 0; y < s_res; y++) {
        const unsigned short* row =
            (const unsigned short*)((const char*)mapped.pData + y * mapped.RowPitch);
        for (int x = 0; x < s_res; x++) {
            float h = rippleH2F(row[x * stride]);
            if (s_particleField)
                particlePeak = (std::max)(particlePeak, std::fabs(rippleH2F(row[x * stride + 2])));
            if (h > best) { best = h; bestX = x; bestY = y; }
        }
    }
    g_dx11.context->Unmap(s_heightStaging, 0);
    float gpuU = ((float)bestX + 0.5f) / (float)s_res;
    float gpuV = ((float)bestY + 0.5f) / (float)s_res;
    (void)elW; (void)elH; (void)expectX; (void)expectY;
    diagLog(
        "GPUPEAK texel=(%d,%d) h=%.5f gpuUV=(%.4f,%.4f) expectUV=(%.4f,%.4f) "
        "duv=(%.4f,%.4f) particlePeakM=%.7f\n",
        bestX, bestY, best, gpuU, gpuV, expectU, expectV,
        gpuU - expectU, gpuV - expectV, particlePeak);
}

void destroyScene() {
    // (#2563) s_sceneTex 族已删 (共享 scenesnap 服务); 扭曲结果缓存保留
    SAFE_RELEASE(s_dispSrv);
    SAFE_RELEASE(s_dispTex);
    s_dispW = s_dispH = 0;
    s_dispValid = false;
}

// (#2563) ensureScene 删除 — 共享快照纹理由 scenesnap 内部按主 RT 尺寸
// 自适应 (重)建, 调用点直接走 captureScene/srv。

bool captureScene(const int* box = nullptr) {
    int w = g_dx11.width, h = g_dx11.height;
    if (w < 1 || h < 1) return false;
    if (!g_dx11.device || !g_dx11.context) return false;   // 防御: 设备移除/未就绪

    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);

    // (#2563) 共享场景快照: box 给定 = 无条件区域拷贝 (区域外不消费, 与原
    // s_sceneTex 区域拷贝语义一致); 无 box = 全屏快照 (SYNCED 时零拷贝复用,
    // STALE 时全屏 CopyResource — 与原无条件全量拷贝内容等价)
    ID3D11ShaderResourceView* srv =
        box ? scenesnap::srvRegion(box) : scenesnap::srv();
    return srv != nullptr;
}

// ============================================================================
// 扭曲结果缓存 — 跳帧(水波帧节流 maxHz)时 blit 上次扭曲画面回 RT。
// 水波是"不透明替换写回 RT"的后处理: 若跳帧直接跳过, 画面在
// "扭曲/干净image"间以 maxHz 交替 = 疯狂闪烁。缓存扭曲后(粒子前)画面,
// 跳帧时原样铺回 → 视觉连续 (波纹以 maxHz 刷新, 与节流语义一致)。
// ============================================================================
static bool ensureDispTex(int w, int h) {
    if (w < 1 || h < 1) return false;
    // (#2564) 格式跟源 (sceneTex=16F / backbuffer): 跨格式 CopyResource 非法
    DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (g_dx11.sceneTex) {
        D3D11_TEXTURE2D_DESC sd = {};
        g_dx11.sceneTex->GetDesc(&sd);
        fmt = sd.Format;
    }
    if (s_dispTex && s_dispW == w && s_dispH == h && s_dispSrv &&
        s_dispFmt == fmt) return true;
    SAFE_RELEASE(s_dispSrv);
    SAFE_RELEASE(s_dispTex);
    s_dispW = s_dispH = 0;
    s_dispFmt = fmt;
    s_dispValid = false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;   // 只作 Copy 目标/SRV 源, 无需 RTV
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_dispTex))) return false;
    g_dx11.device->CreateShaderResourceView(s_dispTex, nullptr, &s_dispSrv);
    if (!s_dispSrv) { SAFE_RELEASE(s_dispTex); return false; }
    s_dispW = w;
    s_dispH = h;
    return true;
}

// ============================================================================
// 风生微波烘焙 (#2419) — 程序化波列 → RG16F 纹理, ps_render 1-tap 采样。
// 重烘 30Hz: 行波相速 ≤6.5rad/s(步进 0.22rad 平滑), 湍流演化 ≤0.18/s,
// 风向低通 τ=0.45s — 全部演化时间常数 >> 33ms, 30Hz 快照无双线性可感跳变。
// 无风(windAmp≈0, CPU 端已归零)跳过: ps_render 以 windAmp 早退不采样,
// 纹理残留旧值无影响。烘焙与渲染共用 s_cb (CBRender 布局)。
// ============================================================================
void drawQuadTo(ID3D11RenderTargetView* rtv, int vpW, int vpH,
                ID3D11PixelShader* ps,
                ID3D11ShaderResourceView* srv0,
                ID3D11ShaderResourceView* srv1,
                ID3D11ShaderResourceView* srv2,
                ID3D11ShaderResourceView* srv3,
                const void* cbData, size_t cbSize,
                ID3D11SamplerState* samp0Override = nullptr,
                const D3D11_RECT* scissor = nullptr);
static void destroyWindTex() {
    SAFE_RELEASE(s_windRtv);
    SAFE_RELEASE(s_windSrv);
    SAFE_RELEASE(s_windTex);
}
static bool ensureWindTex() {
    if (s_windTex && s_windRtv && s_windSrv) return true;
    destroyWindTex();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = (UINT)kWindBakeRes;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_windTex))) return false;
    g_dx11.device->CreateRenderTargetView(s_windTex, nullptr, &s_windRtv);
    g_dx11.device->CreateShaderResourceView(s_windTex, nullptr, &s_windSrv);
    float clear[4] = {0, 0, 0, 0};
    if (s_windRtv) g_dx11.context->ClearRenderTargetView(s_windRtv, clear);
    return s_windRtv && s_windSrv;
}
// 烘焙 pass (applyRender 内、ps_render 之前调用; cb=已填好的 CBRender)
static void bakeWind(const CBRender& cb) {
    if (cb.windAmp <= 1e-5f) return;  // 无风: 渲染端早退不采样
    // #2518: 每帧重烘 (风主令: 波动须平滑均匀无顿挫) — 原 30Hz 节流把相位/风向/
    // 湍流的时间演化量化 (60fps 显示下每快照保持 2 帧 = 可感顿挫)。烘焙 pass 仅
    // 1024² (~0.1ms, 比旧版全屏逐像素程序化便宜 ~8×), 每帧重烘仍低于历史成本;
    // 层只在 中/高 档激活 (低档 windAmp=0 已在上方早退), 低档成本不变。
    s_bakeExecCount++;
    s_windBakeLastT = platformGetTime();
    if (!ensureWindTex() || !s_psWind) return;
    drawQuadTo(s_windRtv, kWindBakeRes, kWindBakeRes, s_psWind,
               nullptr, nullptr, nullptr, nullptr, &cb, sizeof(cb));
}

// 执行帧尾部: 抓取扭曲后的 RT 画面 (applyRender 之后、粒子 overlay 之前)
static void captureDisp(const int* box = nullptr) {
    int w = g_dx11.width, h = g_dx11.height;
    if (w < 1 || h < 1) return;
    if (!ensureDispTex(w, h)) return;

    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);

    D3D11_BOX reg = {};
    if (box) {
        reg.left = (UINT)box[0];
        reg.top = (UINT)box[1];
        reg.right = (UINT)box[2];
        reg.bottom = (UINT)box[3];
        reg.back = 1;
    }
    // #9656: 离屏 sceneTex 直拷 (MSAA 已移除)
    if (g_dx11.sceneTex) {
        if (box)
            g_dx11.context->CopySubresourceRegion(
                s_dispTex, 0, reg.left, reg.top, 0, g_dx11.sceneTex, 0, &reg);
        else
            g_dx11.context->CopyResource(s_dispTex, g_dx11.sceneTex);
    } else {
        ID3D11Texture2D* backBuf = nullptr;
        if (FAILED(g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf)) || !backBuf)
            return;
        if (box)
            g_dx11.context->CopySubresourceRegion(
                s_dispTex, 0, reg.left, reg.top, 0, backBuf, 0, &reg);
        else
            g_dx11.context->CopyResource(s_dispTex, backBuf);
        backBuf->Release();
    }
    s_dispValid = true;
    // (#3024) 记录缓存对应视图: frame() 节流跳帧铺回前比对, 变化=强制执行帧
    ImageXform vxf = makeImageXform();
    if (vxf.ok) {
        s_dispView[0] = vxf.cx;   s_dispView[1] = vxf.cy;
        s_dispView[2] = vxf.dw;   s_dispView[3] = vxf.dh;
        s_dispView[4] = vxf.cosR; s_dispView[5] = vxf.sinR;
        s_dispViewValid = true;
    }
}

// 跳帧: 上次扭曲画面原样铺回 RT (不透明全屏)。画面时点=当前帧 image+sway 之前
// 已被本函数覆盖, 后续 sway/ornament/粒子照常叠加 — 与执行帧管线完全一致。
static void blitDispFrame() {
    if (!s_dispValid || !s_dispTex || !s_dispSrv) return;
    int w = g_dx11.width, h = g_dx11.height;
    if (w < 1 || h < 1 || w != s_dispW || h != s_dispH) return;

    // 低特效: 只铺回水波影响区 (mask bbox); mask 外无波纹 = 区域外本帧
    // 干净画面即正确。高帧率下全屏 blit 是低特效水波的成本大头
    // (#3024三轮·架构) 铺回域=效果域推广全档: 整屏 CopyResource 铺回是
    // 「全屏不透明写回」— 陈旧 disp 缓存(任何失效路径漏检)会把旧图片范围
    // 整屏盖回新画面=嵌套残留根; 区域化后域外恒为本帧底图, 域内陈旧≤1执行
    // 帧自愈(与 captureDisp 的 capBox 同域, 帧内视图静止时两域恒重合)。
    int reg[4];
    bool useRegion;
    if (analyticRenderGate()) {
        // (#2514 风主令#11787) 细圈渲染模式: 只铺回上执行帧细圈bbox (区域外=干净画面=正确);
        // 上执行帧全平坦 = 无铺必要, 直接返回 (零blit成本 — 全屏铺回是大头)
        if (!s_lastRingValid) return;
        reg[0] = s_lastRingBox[0]; reg[1] = s_lastRingBox[1];
        reg[2] = s_lastRingBox[2]; reg[3] = s_lastRingBox[3];
        useRegion = true;
    } else {
        useRegion = lowFxRegion(reg);
    }
    D3D11_BOX box = {};
    if (useRegion) {
        box.left = (UINT)reg[0];
        box.top = (UINT)reg[1];
        box.right = (UINT)reg[2];
        box.bottom = (UINT)reg[3];
        box.back = 1;
        if (box.right <= box.left || box.bottom <= box.top ||
            (box.right - box.left >= (UINT)w && box.bottom - box.top >= (UINT)h))
            useRegion = false;
    }

    // #9656: MSAA 已移除 — 离屏 sceneTex 拷贝回写 (解绑RT后 Copy, 重绑)
    if (g_dx11.sceneTex) {
        ID3D11RenderTargetView* nullRtv = nullptr;
        g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
        if (useRegion)
            g_dx11.context->CopySubresourceRegion(
                g_dx11.sceneTex, 0, box.left, box.top, 0, s_dispTex, 0, &box);
        else
            g_dx11.context->CopyResource(g_dx11.sceneTex, s_dispTex);
        g_dx11.context->OMSetRenderTargets(1, &g_dx11.rtv, nullptr);
    } else {
        // backbuffer 直渲回退 (无 sceneTex)
        ID3D11Texture2D* backBuf = nullptr;
        if (FAILED(g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf)) || !backBuf)
            return;
        ID3D11RenderTargetView* nullRtv = nullptr;
        g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);
        if (useRegion)
            g_dx11.context->CopySubresourceRegion(
                backBuf, 0, box.left, box.top, 0, s_dispTex, 0, &box);
        else
            g_dx11.context->CopyResource(backBuf, s_dispTex);
        g_dx11.context->OMSetRenderTargets(1, &g_dx11.rtv, nullptr);
        backBuf->Release();
    }
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    // (#2563) s_dispTex 铺回 = 主 RT 被重写 → 共享快照失效同步 (同 blit 区域)
    scenesnap::dirty(useRegion ? reg : nullptr);
}

void drawQuadTo(ID3D11RenderTargetView* rtv, int vpW, int vpH,
                ID3D11PixelShader* ps,
                ID3D11ShaderResourceView* srv0,
                ID3D11ShaderResourceView* srv1,
                ID3D11ShaderResourceView* srv2,
                ID3D11ShaderResourceView* srv3,
                const void* cbData, size_t cbSize,
                ID3D11SamplerState* samp0Override,
                const D3D11_RECT* scissor) {
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)vpW;
    vp.Height = (float)vpH;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    D3D11_RECT fullSc = {0, 0, vpW, vpH};
    g_dx11.context->RSSetScissorRects(1, scissor ? scissor : &fullSc);
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    g_dx11.context->OMSetBlendState(s_bsOpaque, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_dss, 0);
    g_dx11.context->RSSetState(s_rs);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->VSSetShader(s_vs, nullptr, 0);
    g_dx11.context->PSSetShader(ps, nullptr, 0);
    ID3D11SamplerState* samps[2] = { samp0Override ? samp0Override : s_samp,
                                     s_sampMask ? s_sampMask : s_samp };
    g_dx11.context->PSSetSamplers(0, 2, samps);

    if (cbData && cbSize > 0) {   // blitDispFrame 复用本函数时不带 cb (nullptr,0) — 防 memcpy UB
        D3D11_MAPPED_SUBRESOURCE mapped;
        if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, cbData, cbSize);
            g_dx11.context->Unmap(s_cb, 0);
        }
    }
    g_dx11.context->PSSetConstantBuffers(0, 1, &s_cb);

    // #2419: 4 SRV 槽 — t0=场景 t1=高度场 t2=mask t3=风微波烘焙纹理
    ID3D11ShaderResourceView* srvs[4] = { srv0, srv1, srv2, srv3 };
    g_dx11.context->PSSetShaderResources(0, 4, srvs);
    g_dx11.context->Draw(4, 0);

    ID3D11ShaderResourceView* nullSrv[4] = {};
    g_dx11.context->PSSetShaderResources(0, 4, nullSrv);
}

// ── #2514 低特效批处理 helpers (门=batchDropGate/batchSimGate; 三件套资源见 s_batchResOk) ──
static void mapCB(ID3D11Buffer* cb, const void* data, size_t n) {
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(g_dx11.context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        memcpy(mapped.pData, data, n);
        g_dx11.context->Unmap(cb, 0);
    }
}
// 批处理 draw — 单 quad 全幅 (vs_top_left), PS 逐槽循环判定: 槽环带并集内
// → 完整更新一次 (stencil/高斯与槽无关, 只算一次 = 原路径字节等效); 并集外
// → 基础采样原值写回 (省8-tap邻域采样+ALU)。单 draw 单 quad 全输出 = 无
// quad 间覆盖、ping-pong 协议与全幅路径一致 (#2511 拼接伪影根因排除)。
// cb0/cb1 = 批 CB (调用方先 mapCB)。ps = psDropBatch (单quad全幅)。
void batchDrawQuad(ID3D11RenderTargetView* rtv, ID3D11ShaderResourceView* srvRead,
                   ID3D11PixelShader* ps, ID3D11Buffer* cb0, ID3D11Buffer* cb1,
                   ID3D11ShaderResourceView* evtCntSrv = nullptr,
                   ID3D11ShaderResourceView* evtDropsSrv = nullptr) {
    if (!s_vs || !ps || !cb0 || !cb1) return;
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)s_res; vp.Height = (float)s_res; vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    D3D11_RECT full = { 0, 0, (LONG)s_res, (LONG)s_res };
    g_dx11.context->RSSetScissorRects(1, &full);
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    g_dx11.context->OMSetBlendState(s_bsOpaque, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_dss, 0);
    g_dx11.context->RSSetState(s_rs);
    g_dx11.context->IASetInputLayout(nullptr);   // vs_top_left 无输入元素 (SV_VertexID)
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->VSSetShader(s_vs, nullptr, 0);
    g_dx11.context->PSSetShader(ps, nullptr, 0);
    g_dx11.context->PSSetSamplers(0, 1, &s_samp);   // CLAMP (门已排除海洋/WRAP)
    ID3D11Buffer* cbs[2] = { cb0, cb1 };
    g_dx11.context->PSSetConstantBuffers(0, 2, cbs);
    ID3D11ShaderResourceView* srvs[3] = { srvRead, evtCntSrv, evtDropsSrv };
    g_dx11.context->PSSetShaderResources(0, 3, srvs);   // t1/t2 = #3016 GPU事件 (evtFlag=0 不访问)
    g_dx11.context->Draw(4, 0);
    ID3D11ShaderResourceView* nullSrv[4] = {};
    g_dx11.context->PSSetShaderResources(0, 4, nullSrv);   // 解绑 (drawQuadTo 同款)
    // #2514 诊断 (--debug/--log 可见): 批处理路径激活观测 (2s节流)
    static double s_batchDbgT = 0.0;
    if (logDebugEnabled()) {
        double nw = platformGetTime();
        if (nw - s_batchDbgT > 2.0) {
            s_batchDbgT = nw;
            dbgPrint("[ripples#2514] batchDraw active: res=%d\n", s_res);
        }
    }
}
// rOut = 注入σ + ws×年龄步数 + margin (本执行帧全部子步的波前推进余量:
// kMaxSteps(3)×ceil(ws) texel + stencil 邻域 + 2);
// rIn  = max(0, rOut − ws×kLowVisSteps) − margin (波尾同步外移余量) —
// kLowVisSteps=264 风主标定最强链可见期保守上界 (#2511); 年轻波 rIn=0
// → 环带=全圆盘 = 与全幅路径等效; 老龄波芯 = 可见阈值以下区。
// 波圆跨内容域边界: vs_ring 顶点出界被视口裁剪 (几何天然支持, 无需
// wrap 判定/跨缝特判 — 界内环带照常传播)。
// (#2532) 年龄/rIn/rOut 全部仿真步记账 (与 lowWaveUnion 同钟);
// support 修正 0.22 收窄违约 → 回设计契约 ws×kLowVisSteps (带=完整波尾)。
static int lowRingFill(CBWaveBatch& wb) {
    if (s_lowPoolN <= 0) return 0;
    wb.resF = (float)s_res;
    wb.waveCount = (float)s_lowPoolN;
    const float margin =
        2.0f + 3.0f * ceilf((std::min)(s_waveSpeed, 8.0f));
    int n = 0;
    for (int i = 0; i < s_lowPoolN && i < 64; i++) {
        const LowWave& w = s_lowPool[(s_lowPoolHead + i) % 64];
        if (w.hu < 0.0f) continue;   // 注入帧待填 (本轮注入 pass 随后补)
        long long ageSt = s_simSteps - w.step0;
        if (ageSt < 0) ageSt = 0;
        float* slot = reinterpret_cast<float*>(&wb.waves[n]);   // [cu,cv,rIn,rOut,age,σ,str,pad]
        slot[0] = w.hu; slot[1] = w.hv;
        float rOut = w.r0 + s_waveSpeed * (float)ageSt + margin;
        // 细圈支撑带宽 = 波可见尾长 ws×kLowVisSteps (设计契约: 波尾折射可见
        // 期=kLowVisSteps 步; 旧 0.22 标定收窄到 0.66s 等效 = 带外 33% 幅值
        // 冻结鬼影, #2532 已删传播 strip 路径, 解析路径(禁用中)同步修正)
        float support = s_waveSpeed * (float)kLowVisSteps + margin;
        float rIn = rOut - support;
        if (rIn < 0.0f) rIn = 0.0f;
        slot[2] = rIn;
        slot[3] = rOut;
        // 解析PS字段 (批quad路径不消费, 零值=等价原行为)
        slot[4] = (float)ageSt / (float)kSimHz;   // 仿真秒 (60Hz 步进折算)
        slot[5] = w.r0;              // σ (texel, 池槽登记值)
        slot[6] = w.strength;
        n++;
    }
    wb.waveCount = (float)n;
    return n;
}
// (#2514 风主令#11787) 细圈覆盖区 → 屏幕AABB: 每波HF圆按 imageToHf 逆链投到图片UV
// (各向异性→椭圆), 16点采样旋转投影取保守包围 ∪ + halo (ps_render 折射位移采样余量
// = perturbance×maxSide+8, ≥16 — 区域外样本=陈旧sceneTex=与原版全屏采集的差异源)。
// false=无波/退化 (全域平坦=恒等区, 三pass可全跳)
static bool lowRingScreenBox(int out[4], const CBWaveBatch& wb, int n,
                             const ImageXform& xf, float perturbance) {
    if (n <= 0 || !xf.ok) return false;
    const float maxSide = (std::max)(xf.dw, xf.dh);
    const float asp = maxSide / (std::max)((std::min)(xf.dw, xf.dh), 1e-4f);   // ≥1 (imageToHf同族各向异性)
    const float halo = (std::max)(16.0f, perturbance * maxSide + 8.0f);
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int i = 0; i < n && i < 64; i++) {
        const float* slot = reinterpret_cast<const float*>(&wb.waves[i]);   // [cu,cv,rIn,rOut,...]
        const float rOut = (std::max)(slot[3], 0.0f);
        for (int k = 0; k < 16; k++) {
            const float ang = k * (6.2831853f / 16.0f);
            // HF圆 → HF uv → 图片UV (imageToHf逆链) → 屏幕px (imageUVToScreenUV同式)
            const float hu = slot[0] + cosf(ang) * rOut / (std::max)(wb.resF, 1.0f);
            const float hv = slot[1] + sinf(ang) * rOut / (std::max)(wb.resF, 1.0f);
            float iu, iv;
            if (asp > 1.0f) { iu = hu; iv = hv * asp; }    // 横图: hf=(u, v/asp)
            else            { iu = hu / asp; iv = hv; }    // 竖图: hf=(u*asp, v)
            const float lx = (iu - 0.5f) * xf.dw, ly = (iv - 0.5f) * xf.dh;
            const float px = xf.cx + xf.cosR * lx - xf.sinR * ly;
            const float py = xf.cy + xf.sinR * lx + xf.cosR * ly;
            x0 = (std::min)(x0, px); y0 = (std::min)(y0, py);
            x1 = (std::max)(x1, px); y1 = (std::max)(y1, py);
        }
    }
    const int bx = (std::max)(0, (int)floorf(x0 - halo));
    const int by = (std::max)(0, (int)floorf(y0 - halo));
    const int ex = (std::min)((int)g_dx11.width, (int)ceilf(x1 + halo));
    const int ey = (std::min)((int)g_dx11.height, (int)ceilf(y1 + halo));
    if (ex - bx < 1 || ey - by < 1) return false;
    out[0] = bx; out[1] = by; out[2] = ex; out[3] = ey;
    return true;
}
// #2514 细圈解析版 draw — vs_ring 环带 strip 几何 (各波支撑带并集覆盖) + 解析
// 合成 PS (像素级 Σ 全波 = 线性系统解, 重叠区同值幂等)。PS 无输入纹理 (纯解析
// 查表) = 与 RTV 写零冲突。调用方已 fillWaveTable+mapCB(s_cbWaveBatch)。
static void drawRingStripsAnalytic(ID3D11RenderTargetView* rtv, int waveCount) {
    if (!s_vsRing || !s_psRingAnalytic || !s_cbWaveBatch || waveCount <= 0) return;
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)s_res; vp.Height = (float)s_res; vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    D3D11_RECT full = { 0, 0, (LONG)s_res, (LONG)s_res };
    g_dx11.context->RSSetScissorRects(1, &full);
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    g_dx11.context->OMSetBlendState(s_bsOpaque, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_dss, 0);
    g_dx11.context->RSSetState(s_rs);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->VSSetShader(s_vsRing, nullptr, 0);
    g_dx11.context->PSSetShader(s_psRingAnalytic, nullptr, 0);
    ID3D11Buffer* b1 = s_cbWaveBatch;   // 单缓冲双槽: VS b1 / PS b0 (布局一致)
    g_dx11.context->VSSetConstantBuffers(1, 1, &b1);
    g_dx11.context->PSSetConstantBuffers(0, 1, &b1);
    g_dx11.context->Draw(100 * waveCount, 0);
}
// (#2514 风主令#11787) 渲染strip pass — vs_ring投影模式(pad0[0]=1)细圈几何 + 现成
// ps_render: 平坦像素恒等 → 只对细圈像素跑PS = 逐像素等价原版全屏输出 (中高档不走此路径)。
// 绑定: PS b0=s_cb(CBRender,调用方已mapCB), VS b1=s_cbWaveBatch(已mapCB含flag), VS b2=s_cb;
// t0=场景 t1=高度场[s_read] t2=mask(可null) t3=风微波; RT=主RT (几何区外=本帧画面=正确)
static void drawRingStripsRender(ID3D11RenderTargetView* rtv, int waveCount,
                                 ID3D11ShaderResourceView* maskSrv) {
    if (!s_vsRing || !s_psRender || !s_cb || !s_cbWaveBatch || waveCount <= 0) return;
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width; vp.Height = (float)g_dx11.height; vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    D3D11_RECT full = { 0, 0, (LONG)g_dx11.width, (LONG)g_dx11.height };
    g_dx11.context->RSSetScissorRects(1, &full);
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    g_dx11.context->OMSetBlendState(s_bsOpaque, nullptr, 0xffffffff);
    g_dx11.context->OMSetDepthStencilState(s_dss, 0);
    g_dx11.context->RSSetState(s_rs);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->VSSetShader(s_vsRing, nullptr, 0);
    g_dx11.context->PSSetShader(s_psRender, nullptr, 0);
    ID3D11SamplerState* samps[2] = { s_samp, s_sampMask };
    g_dx11.context->PSSetSamplers(0, 2, samps);
    ID3D11Buffer* vsCbs[2] = { s_cbWaveBatch, s_cb };   // VS b1=batch(投影flag), b2=CBRender(投影链)
    g_dx11.context->VSSetConstantBuffers(1, 2, vsCbs);
    g_dx11.context->PSSetConstantBuffers(0, 1, &s_cb);  // PS b0 = CBRender
    ID3D11ShaderResourceView* srvs[4] = { scenesnap::srv(), s_heightSrv[s_read], maskSrv, s_windSrv };
    g_dx11.context->PSSetShaderResources(0, 4, srvs);
    g_dx11.context->Draw(100 * waveCount, 0);
    ID3D11ShaderResourceView* nullSrv[4] = {};
    g_dx11.context->PSSetShaderResources(0, 4, nullSrv);   // 解绑 (drawQuadTo 同款)
}
// #3016 粒子触水事件 GPU 展开 — cs_drop_events (64线程) 读 waterEvents SRV,
// 在 GPU 上完成 kind策略/透视衰减/海洋世界半径换算/HF映射/限流, 输出批落点
// 槽 + 计数。CPU 侧零回读、零逐事件工作 (旧链: staging Copy+Query+Map →
// pendingWaterDrops_队列 → main drain → injectDropAt 逐落点全幅 pass)。
static bool expandWaterEvents(const ImageXform& xf) {
    auto* ctx = g_dx11.context;
    CBEvtExpand cb = {};
    cb.adv[0] = s_advAccum[0];
    cb.adv[1] = s_advAccum[1];
    cb.imgAspect = (std::max)(xf.dw, 1e-4f) / (std::max)(xf.dh, 1e-4f);
    cb.imgLenPx = (std::max)(xf.dw, xf.dh);
    cb.imgDh = (std::max)(xf.dh, 1.0f);
    cb.hfRes = (float)s_res;
    cb.dropRadiusPx = s_evtPolicy.dropRadiusPx;
    cb.strengthScale = s_evtPolicy.strengthScale;
    cb.persp = (std::max)(0.0f, (std::min)(1.0f, s_evtPolicy.perspective));
    cb.fovV = s_evtPolicy.fovV;
    cb.horizonV = s_evtPolicy.horizonV;
    cb.camH = (std::max)(s_evtPolicy.camH, 0.5f);
    cb.oceanOn = s_evtPolicy.oceanOn ? 1.0f : 0.0f;
    cb.oceanWorld = (s_evtPolicy.oceanOn && s_renderSuppressed) ? 1.0f : 0.0f;
    cb.worldOn = s_worldOn ? 1.0f : 0.0f;
    cb.boxSize = s_boxSize;
    cb.boxCenter[0] = s_boxC[0];
    cb.boxCenter[1] = s_boxC[1];
    cb.worldAdv[0] = s_worldAdv[0];
    cb.worldAdv[1] = s_worldAdv[1];
    mapCB(s_cbEvtExpand, &cb, sizeof(cb));

    // 粒子 physics CS 的 u6 UAV 绑定与本帧 t0 SRV 读同源资源 → 先解绑
    // (physics 每次 dispatch 自行重绑, 无副作用)
    ID3D11UnorderedAccessView* nullUav[4] = {};
    ctx->CSSetUnorderedAccessViews(6, 1, nullUav, nullptr);
    ctx->CSSetShader(s_csDropEvents, nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, &s_cbEvtExpand);
    ctx->CSSetShaderResources(0, 1, &s_evtInSrv);
    ID3D11UnorderedAccessView* uavs[2] = { s_evtDropsUav, s_evtCntUav };
    ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    UINT zero[4] = { 0, 0, 0, 0 };
    ctx->ClearUnorderedAccessViewUint(s_evtCntUav, zero);
    ctx->Dispatch(8, 1, 1);   // 256 事件槽 / 32线程组
    // UAV→SRV 交接: 解绑计算阶段 UAV (批 PS 随后以 SRV 读同资源)
    ctx->CSSetUnorderedAccessViews(0, 2, nullUav, nullptr);
    // t0(粒子 waterEvents SRV)必须解绑 — physics 下一帧在 u6 以 UAV 写同源资源,
    // FL11 禁止同资源同时绑 SRV+UAV (CSSetShader(null) 不清绑定, 残留=冲突)
    ID3D11ShaderResourceView* nullSrv[1] = {};
    ctx->CSSetShaderResources(0, 1, nullSrv);
    ctx->CSSetShader(nullptr, nullptr, 0);
    return true;
}

// 批注入 flush — 单 quad 汇总本执行帧全部落点: CPU 落点 (CB 32槽) + GPU 粒子
// 触水事件 (SRV ≤256槽) 合并一次全幅 draw。逐槽判定叠加数学可交换, 与逐注入
// swap 链等价; 调用点 = 执行帧第一次 updateSim 之前 (保持注入→传播顺序)。
static void flushBatchDrops(const ImageXform& xf) {
    const bool wantEvt = s_evtPending && s_evtInSrv && s_evtResOk && s_csDropEvents;
    if (s_evtPending && s_evtInSrv && !wantEvt) {
        static bool s_warned = false;   // 一次性: CS/资源缺失 → 事件降级
        if (!s_warned) { s_warned = true; dbgPrint("[ripples#3016] 事件展开资源未就绪(CS/SRV缺失), 粒子触水事件不注入\n"); }
    }
    const bool evt = wantEvt && expandWaterEvents(xf);
    if (evt) s_evtLastStep = s_simSteps;   // #3375 记录GPU触水事件仿真步 (海洋闲置旁路判残波衰减)
    s_evtPending = false;
    if (s_batchDropN <= 0 && !evt) return;
    if (!batchInjectOk()) { s_batchDropN = 0; return; }
    const int nCpu = s_batchDropN;
    CBFlags flags = { nCpu, evt ? 1 : 0, s_particleField ? 1 : 0, 0 };
    mapCB(s_cbFlags, &flags, sizeof(flags));
    mapCB(s_cbDropBatch, &s_batchDropsCpu, sizeof(s_batchDropsCpu));
    batchDrawQuad(s_heightRtv[s_write], s_heightSrv[s_read], s_psDropBatch,
                  s_cbDropBatch, s_cbFlags,
                  evt ? s_evtCntSrv : nullptr, evt ? s_evtDropsSrv : nullptr);
    std::swap(s_write, s_read);
    s_batchDropN = 0;
    // (#3016 诊断 --debug/--log) 纯GPU事件链活体自证 + 高度场峰值取证
    // (staging 回读仅调试帧发生, 付费/正式路径零成本)
    if (evt && logDebugEnabled()) {
        s_evtFrames++;
        static double s_evtDbgT = 0.0;
        double nw = platformGetTime();
        if (nw - s_evtDbgT > 2.0) {
            s_evtDbgT = nw;
            UINT evtN = 0;
            if (s_evtCntBuf) {
                if (!s_evtCntStaging) {
                    D3D11_BUFFER_DESC sd = {};
                    sd.ByteWidth = 16;
                    sd.Usage = D3D11_USAGE_STAGING;
                    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    g_dx11.device->CreateBuffer(&sd, nullptr, &s_evtCntStaging);
                }
                if (s_evtCntStaging) {
                    g_dx11.context->CopyResource(s_evtCntStaging, s_evtCntBuf);
                    D3D11_MAPPED_SUBRESOURCE mapped = {};
                    if (SUCCEEDED(g_dx11.context->Map(s_evtCntStaging, 0, D3D11_MAP_READ, 0, &mapped))) {
                        evtN = ((const UINT*)mapped.pData)[0];
                        g_dx11.context->Unmap(s_evtCntStaging, 0);
                    }
                }
            }
            dbgPrint("[ripples#3016] evtExpand frames=%ld res=%d ocean=%d world=%d "
                     "anchor=%.3f cpuDrops=%d evtN=%u\n",
                     s_evtFrames, s_res, (int)s_evtPolicy.oceanOn,
                     (int)s_evtPolicy.oceanWorld, s_evtPolicy.horizonV, nCpu, evtN);
            logGpuPeak(0.0f, 0.0f, 1.0f, 1.0f, 0.5f, 0.5f);
        }
    }
}

// 线段落点 — 鼠标轨迹「棍子划水」连续线状波源 (点到线段 SDF 负高斯)
// (iu0,iv0)→(iu1,iv1): 图片 UV 线段; 透视衰减取两端平均 (帧内段短, 误差可忽略)
void dropSegAtImageUV(float iu0, float iv0, float iu1, float iv1,
                       float dw, float dh, float radiusPx, float strength,
                       const char* kind, bool skipPerspFade) {
    s_stTry++; s_stWinTry++;   // #2527统计
    const bool quiet = (kind && kind[0] == 'b' && kind[1] == 'a' &&
                        kind[2] == 's' && kind[3] == 's');
    if (dw < 1.0f || dh < 1.0f) return;
    if (iu0 < 0.0f || iu0 > 1.0f || iv0 < 0.0f || iv0 > 1.0f) return;
    if (iu1 < 0.0f || iu1 > 1.0f || iv1 < 0.0f || iv1 > 1.0f) return;
    // 低特效波源准入: 交互/声场/雨雹三通道 (#2514 声场独立 — 风主令#11746:
    // 高音量强水波优先通过, 绝不被雨的吞吐稀释抽签误伤)
    int slotL = -1;
    if (s_lowMode) {
        const double nowL = platformGetTime();
        // 交互波(move/click): 用户操作优先 — 满池时挤掉最老
        const bool isInteract = kind && (kind[0] == 'm' || kind[0] == 'c');
        // (#2514) 声场波: kind="snd" (pendingDrops.sound=true 消费时传)
        const bool isSound = kind && kind[0] == 's' && kind[1] == 'n';
        if (kind && kind[0] == 'm' && kind[1] == 'o') {          // "move"
            // 低档 2D 水波: move 退化为离散点。海洋世界盒保持线段, 木棍划水连续。
            if (!s_worldOn) {
                iu1 = iu0; iv1 = iv0;
                if (nowL - s_lowLastMoveT < kLowMoveMinDt) return;
                s_lowLastMoveT = nowL;
            }
        }
        while (s_lowPoolN > 0 &&
               s_simSteps - s_lowPool[s_lowPoolHead].step0 > kLowVisSteps) {
            s_lowPoolHead = (s_lowPoolHead + 1) % 64;
            s_lowPoolN--;
        }
        if (!isInteract) {
            // ── (#2514 风主令) 环境+声场准入 = 纯池占用限流 (kLowEnvMax=48) ──
            // 音乐 bins 簇发 (鼓点瞬间 5-10 impact 同帧) — 任何正粒度令牌
            // (62.5ms/12.5ms) 都把同帧后续 impact 拒掉 → 每簇只放 1 波 →
            // 放行率 8/s → 池 25 波 (实测), 高档同簇全放 84 波 = 密度差 3.4 倍
            // (风主"低档波数远远不到60"根因)。改纯占用限流: 簇内全放 → 环境池
            // 自然填满 48 → FIFO 同率进出 (28/s 尝试恒速补位) 无呼吸振荡;
            // 间歇爆发根修不回退 (池满 48/60 拒绝 + 3s 自然寿命 FIFO 淘汰)
            int envIn = 0;
            for (int i = 0; i < s_lowPoolN; i++) {
                const LowWave& w0 = s_lowPool[(s_lowPoolHead + i) % 64];
                if (!w0.interact) envIn++;
            }
            if (envIn >= kLowEnvMax) { s_stEnvFull++; return; }   // 满48: 拒绝 (不驱逐)
            // #2527风主令: 槽位紧张时(环境池≥3/4), 强度微弱的波不占用宝贵
            // 配额 — 微弱波视觉≈无, 占48槽致"统计满员画面无波"
            if (envIn >= kLowEnvMax - 12 && strength < 0.10f) { s_stEnvFull++; return; }
        }
        if (s_lowPoolN >= kLowPoolMax) { s_stPoolFull++; return; }   // 池满60: 一律拒绝 (无驱逐)
        slotL = (s_lowPoolHead + s_lowPoolN) % 64;
        s_lowPool[slotL].t = nowL;
        s_lowPool[slotL].step0 = s_simSteps;   // (#2532) 池记账基准 (仿真步)
        s_lowPool[slotL].hu = s_lowPool[slotL].hv = -1.0f;  // 注入 pass 算出 UV 后填
        s_lowPool[slotL].strength = strength;
        s_lowPool[slotL].interact = isInteract;
        s_lowPool[slotL].sound = isSound;
        s_lowPoolN++;
        s_lowLastInjectT = nowL;
        s_lowHadInject = true;
        s_stPass++; s_stWinPass++;   // #2527统计
        // (#2511) 波源参数与高档逐值一致 (风主令: 每个水波渲染效果与原有
        // 完全一致; #2429续3 的半径×1.8/强度×2.0 观感补偿已删)
    }
    const float iu = 0.5f * (iu0 + iu1);
    const float iv = 0.5f * (iv0 + iv1);

    // 透视高度衰减: 触发点越高(顶部 v→0) 强度越小
    // 系数 = 1 - (透视特效 * 高度), 高度 = 1 - v ∈ [0,1]
    // 声场模式 (skipPerspFade) 跳过此衰减: 中高频定位在水面顶部不应被削弱
    const float p = (std::max)(0.0f, (std::min)(1.0f, s_perspective));
    const float height = 1.0f - iv;
    float hCoef = skipPerspFade ? 1.0f : (1.0f - p * height);
    if (hCoef < 0.1f) hCoef = 0.1f;  // 不完全归零: 避免视觉断层
    strength *= hCoef;
    // #10283 海洋模式: 注入半径=世界恒定 (真实3D涟漪, 近大远小由透视投影
    // 自然呈现) — 旧屏幕像素半径全场等大=2D伪波根因。半径不再走 hCoef 高度
    // 衰减 (世界恒定已隐含透视缩小)。
    // 数值链(全部可验证): 「细节波」定义=dx11_ocean_fft L490 权威标定「200m
    // 取景下≈1%图宽=毛细波纹理观感」→ 环σ=0.65m (res1024 档=10 texel σ,
    // ≥8 texel 模拟可分辨下限); 波高目标 0.14m=细节级联位移(0.30×H≈0.13m)
    // 字面量级 (主波 0.85×H 的 ~16%) → 法线链×0.55 毛细纹理主力, vs 顶点
    // 增益×0.8 (环<网格cell, 顶点只响应粗包络, 高频视觉归法线链)。
    // 投影同源 skImageUVToRay(#9745 波速对齐同式): t=camH/-sin((hzv-v)·fovV),
    // 图片 v 全跨世界米=2·t·tan(fovV/2) → 等效像素 = R/vSpan·dh。
    // 平流=采样域偏移(adv 日志实证推进正常, 与浮叶/FFT 三方同速)。
    // #9642 的"保留40%跳稀"已移至 injectRandomDrops 入队时 (只稀疏雨/雹/微风
    // 环境注入): 此处是 click/move/声场/鱼群全部注入的共用路径, 跳稀会丢
    // 60% 点击落点(#9656 "点击大概率无效"根因) + 划水线段断续(十二轮前
    // jump阈值/锁存修复无效的真因 — 它们修在错误层面)
    float worldRm = 0.0f;
    if (weather::params().oceanEnabled) {
        const float fovV = weather::params().fovVRad();  // #2412 相机视角(=dx11_ocean同源)
        float hzv = s_evtPolicy.horizonV;   // #3016 锚=海洋几何地平线(main注入, 与渲染/粒子链同源)
        if (hzv < 0.0f) hzv = 0.0f;
        if (hzv > 0.92f) hzv = 0.92f;
        float sinP = sinf((hzv - iv) * fovV);   // <0=地平线下(水面)
        if (sinP < -0.02f) {                    // 贴地平线带(t>225m)不注入
            if (s_renderSuppressed) {
                worldRm = radiusPx * (0.65f / 20.0f);  // 世界半径 m (σ)
                strength *= 3.0f;   // #2527风主令: 海洋水波实际强度×3
                if (!s_worldOn) {
                    const float camHc = (std::max)(weather::params().camHeight,
                                                   weather::Params::kCamHeightMin);
                    const float t = camHc / -sinP;
                    const float vSpanM = 2.0f * t * tanf(fovV * 0.5f);
                    radiusPx = worldRm / vSpanM * dh;
                }
            }
        } else {
            s_stOceanRej++;   // #2527统计: 地平线以上/贴线拒绝
            return;   // 地平线以上/贴线: 非可采样水面
        }
    } else {
        radiusPx *= hCoef;   // 图片2D模式: 既有透视高度衰减 (强度+半径)
    }

    float L = (std::max)(dw, dh);
    float radiusUV = radiusPx / L;
    CBDrop cb = {};
    if (s_worldOn && s_boxSize >= 1.0f) {
        float x0, z0, x1, z1;
        if (!imageUVToRippleXZ(iu0, iv0, dw, dh, x0, z0)) return;
        if (!imageUVToRippleXZ(iu1, iv1, dw, dh, x1, z1)) return;
        worldXZToRippleUV(x0, z0, cb.dropUV[0], cb.dropUV[1]);
        worldXZToRippleUV(x1, z1, cb.segEnd[0], cb.segEnd[1]);
        // 线段裁到世界盒: 起点出盒整段丢弃会把划水切成断点
        if (!clipRippleSeg01(cb.dropUV[0], cb.dropUV[1],
                             cb.segEnd[0], cb.segEnd[1]))
            return;
        radiusUV = worldRm / s_boxSize;
    } else {
        imageUVToHf(iu0, iv0, dw, dh, s_perspective, cb.dropUV[0], cb.dropUV[1]);
        imageUVToHf(iu1, iv1, dw, dh, s_perspective, cb.segEnd[0], cb.segEnd[1]);
    }
    // #10288 平流=采样域偏移: 注入写内容域 HF[c0-adv] (消费端 c-adv 采样 →
    // 注入即时屏幕显示于鼠标处, 之后波心随水流顺流而下)。旧 +adv 回写是
    // 双重根因: c0+adv 出 RTV quad 域 [0,1)²=整段无效(adv 大时)=「鼠标波
    // 偶尔有效」, 且即时显示位置=c0+2·adv 偏离鼠标=「波心偏差」。
    // 端点 frac 回卷 [0,1); 跨缝线段(帧内鼠标划过 HF 域 0 缝)平移 segEnd
    // 同周期, 出界半段被 quad 自然裁掉 (断段≤帧内位移, 下一帧相邻段即接上;
    // 点注入[雨/声场/点击] frac 后恒有效)
    // #2518 注入补偿仅海洋模式: 海洋消费端 (dx11_ocean cb.rippleAdvU/V →
    // ps_ocean/vs_grid 以 -advUV 采样) 要求注入写内容域 HF[c0-adv] 保持
    // 域一致; 2D 路径 (ps_render.hlsl #2518) 已直采 hf 不平流 → 注入必须
    // 不补偿 (=屏幕域直写), 否则双重偏移。2D 下 floorf 对 [0,1) 输入 no-op。
    // #2527 根修: 补偿仅在海洋真渲染消费 (s_renderSuppressed=shouldRun) 时
    // 生效 — 低档海洋被禁用时 ps_render(直采)接管渲染, 若仍 -adv 补偿则
    // 全部波错位 -adv (adv 随 flowSpeed 持续漂移 → "越来越稀疏彻底无波",
    // 鼠标波同样错位; w3.jpg实测)。2D 接管时直写屏幕域。
    if (!s_worldOn && weather::params().oceanEnabled && s_renderSuppressed) {
        cb.dropUV[0] -= s_advAccum[0];
        cb.dropUV[1] -= s_advAccum[1];
        cb.segEnd[0] -= s_advAccum[0];
        cb.segEnd[1] -= s_advAccum[1];
    }
    if (!s_worldOn) {
        cb.dropUV[0] -= floorf(cb.dropUV[0]);
        cb.dropUV[1] -= floorf(cb.dropUV[1]);
        cb.segEnd[0] -= floorf(cb.segEnd[0]);
        cb.segEnd[1] -= floorf(cb.segEnd[1]);
        if (cb.segEnd[0] - cb.dropUV[0] > 0.5f) cb.segEnd[0] -= 1.0f;
        else if (cb.dropUV[0] - cb.segEnd[0] > 0.5f) cb.segEnd[0] += 1.0f;
        if (cb.segEnd[1] - cb.dropUV[1] > 0.5f) cb.segEnd[1] -= 1.0f;
        else if (cb.dropUV[1] - cb.segEnd[1] > 0.5f) cb.segEnd[1] += 1.0f;
    }
    // 高度场纹理空间圆形落点: 波纹在HF中各向同性传播→映射回屏幕为圆形
    // perspective扁椭圆由渲染层dHyDsy=1/stretch实现, 不影响HF传播
    // 最小texel半径: 防止亚像素点脉冲 (音乐/雨丝小落点 < 1 texel → 棋盘纹)
    // 保证初始波形覆盖≥2 texel → 平滑圆形而非单texel激活
    const float minRadiusUV = 2.0f / (float)s_res;
    if (radiusUV < minRadiusUV) radiusUV = minRadiusUV;
    cb.radiusX = radiusUV;
    cb.radiusY = radiusUV;
    cb.strength = strength;

    // #3103 高特效仿真域 scissor: 登记波圆(HF UV中心+σ texel+注入步), 不reject任何drop
    if (!s_lowMode) {
        int slot = s_scHead; s_scHead = (s_scHead + 1) & 255;   // ring 满覆盖最老(已衰减不可见)
        float r0 = radiusUV * (float)s_res;
        if (cb.segEnd[0] >= 0.0f && cb.segEnd[0] < 1.0f &&
            cb.segEnd[1] >= 0.0f && cb.segEnd[1] < 1.0f) {
            const float sdx = (cb.segEnd[0] - cb.dropUV[0]) * (float)s_res;
            const float sdy = (cb.segEnd[1] - cb.dropUV[1]) * (float)s_res;
            const float halfSeg = 0.5f * sqrtf(sdx * sdx + sdy * sdy);
            if (halfSeg > r0) r0 = halfSeg;   // 线段波圆覆盖两端
        }
        s_scWaves[slot].hu = cb.dropUV[0];
        s_scWaves[slot].hv = cb.dropUV[1];
        s_scWaves[slot].r0 = (std::max)(r0, 2.0f);
        s_scWaves[slot].step0 = s_simSteps;
    }

    // #2429 低特效波圆登记 (域中心/σ texel) — psUpdate scissor 依据;
    // 线段波 r0=σ+半弦长 (圆覆盖两端); 跨缝(segEnd 出界)只按 dropUV 圆
    if (slotL >= 0) {
        s_lowPool[slotL].hu = cb.dropUV[0];
        s_lowPool[slotL].hv = cb.dropUV[1];
        float r0 = radiusUV * (float)s_res;
        if (cb.segEnd[0] >= 0.0f && cb.segEnd[0] < 1.0f &&
            cb.segEnd[1] >= 0.0f && cb.segEnd[1] < 1.0f) {
            const float sdx = (cb.segEnd[0] - cb.dropUV[0]) * (float)s_res;
            const float sdy = (cb.segEnd[1] - cb.dropUV[1]) * (float)s_res;
            const float halfSeg = 0.5f * sqrtf(sdx * sdx + sdy * sdy);
            if (halfSeg > r0) r0 = halfSeg;
        }
        s_lowPool[slotL].r0 = (std::max)(r0, 2.0f);
    }
    // psDrop 恒全幅 (见下方 drawQuadTo 注释); 低特效波圆登记仅用于 union

    if (!quiet) {
        diagLog(
            "DROP %s iuv=(%.4f,%.4f)->(%.4f,%.4f) "
            "hf=(%.4f,%.4f)->(%.4f,%.4f) "
            "rXY=(%.5f,%.5f) "
            "rPx=%.1f str=%.4f\n",
            kind ? kind : "?",
            iu0, iv0, iu1, iv1,
            cb.dropUV[0], cb.dropUV[1], cb.segEnd[0], cb.segEnd[1],
            cb.radiusX, cb.radiusY,
            radiusPx, strength);
    }
    // (#2511) psDrop 恒全幅写入: 高度场是 A/B ping-pong 双缓冲, 低特效波点
    // bbox 裁剪只更新写纹理局部, swap 后"1步前状态+戳记"被当权威场传播 =
    // 新旧状态拼接补丁 (低特效虚线伪影来源之一)。全幅 = 与高档同一协议,
    // 成本 ≈ 每帧 1 个 pass (性能大头 psUpdate 波区裁剪保留)。
    // #2514: 门内改为登记进执行帧批 (槽=32, 单 draw flush — PS 域外原值写回
    // = ping-pong 协议与全幅单 draw 一致); 容量/门不满足 → 立即画原路径
    if (batchInjectOk() && s_batchDropN < 32) {
        memcpy(&s_batchDropsCpu.drops[s_batchDropN++], &cb, sizeof(CBDrop));
    } else {
        drawQuadTo(s_heightRtv[s_write], s_res, s_res, s_psDrop,
                   s_heightSrv[s_read], nullptr, nullptr, nullptr, &cb, sizeof(cb),
                   nullptr, nullptr);
        std::swap(s_write, s_read);
    }

    // GL鱼群折射落点转发 — GL自有水波sim同源注入 (雨/雹/微风/鼠标/声浪
    // 全事件统一经此函数, 转发透视衰减后的radiusPx/strength)
    if (s_glForwardFn) s_glForwardFn(iu0, iv0, iu1, iv1, radiusPx, strength);

    if (!quiet && s_dropDiagLeft > 0) {
        s_dropDiagLeft--;
        logGpuPeak(0.5f * (iu0 + iu1) * dw, 0.5f * (iv0 + iv1) * dh, dw, dh,
                   cb.dropUV[0], cb.dropUV[1]);
    }
}

void dropAtImageUV(float iu, float iv, float dw, float dh,
                      float radiusPx, float strength, const char* kind,
                      bool skipPerspFade) {
    // 单点注入转线段注入接口 (segEnd=起点时 ps_drop SDF 退化为单点高斯,
    // click/雨滴/声场/微风等所有点注入路径行为完全不变)
    dropSegAtImageUV(iu, iv, iu, iv, dw, dh, radiusPx, strength, kind, skipPerspFade);
}

// vfxD衰减速度(damp) → 高度耗散(heightDamp) 联动映射 (分段线性锚点)
// #11773: 原曲线 hd∈[0.976,0.968] 半衰期仅 0.48s→0.36s, 滑条全程视觉无感;
// 且 vfxD=0 承诺"永不衰减"实际 3s 衰减光. 重标: 全程有感 + 两锚点零回归:
//   damp=1.00000(vfxD=0  "永不衰减") → hd=0.9990 半衰期~11.5s (放开)
//   damp=0.99500(vfxD=0.6 标准)      → hd=0.9755 半衰期~0.48s (原值不动)
//   damp=0.96167(vfxD=1.0 低档钳点)  → hd=0.9722 ~234步<264预算 (原值不动)
//   damp=0.92000(vfxD=1.5 顶档)      → hd=0.9550 半衰期~0.25s, 1s→6% (更狠)
// 软重置 damp=0.92 → hd=0.9550: 消散更快, 正合"快速消散"意图.
float dampToHeightDamp(float damp) {
    static const float kD[] = { 0.92f, 0.96167f, 0.995f, 1.0f };
    static const float kH[] = { 0.9550f, 0.9722f, 0.9755f, 0.9990f };
    if (damp <= kD[0]) return kH[0];
    for (int i = 1; i < 4; i++) {
        if (damp <= kD[i]) {
            float t = (damp - kD[i - 1]) / (kD[i] - kD[i - 1]);
            return kH[i - 1] + (kH[i] - kH[i - 1]) * t;
        }
    }
    return kH[3];
}

// 低特效仿真区 (高度场 texel 空间矩形): 活跃波圆 union + stencil margin。
// 波前半径 = 注入σ + waveSpeed×年龄步数 (texel/步 线性, 仿真步记账)。
// false = 无活跃波。跨域缝/越界的波 → 保守全屏矩形 (回卷使局部 bbox 不成立)。
static bool lowWaveUnion(D3D11_RECT* out) {
    // (#2532) 逐出/半径全部按仿真步记账: 1 基础步 = 波前推进 ws texel +
    // 全场 hd 衰减一次。墙钟年龄在慢机(WARP, 仿真 10~50 步/s)上按 60Hz 假账
    // 高估衰减与波前 → 可见波被逐出/半径虚大 = 冻结鬼影根因;
    // ageSteps ≥ kLowVisSteps 时波已衰减到折射不可见 (hd^264≈0.1%), 逐出零残留。
    while (s_lowPoolN > 0 &&
           s_simSteps - s_lowPool[s_lowPoolHead].step0 > kLowVisSteps) {
        s_lowPoolHead = (s_lowPoolHead + 1) % 64;
        s_lowPoolN--;
    }
    if (s_lowPoolN <= 0) return false;
    const float resf = (float)s_res;
    int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN;
    bool cross = false;
    for (int i = 0; i < s_lowPoolN; i++) {
        const LowWave& w = s_lowPool[(s_lowPoolHead + i) % 64];
        if (w.hu < 0.0f) continue;   // 注入帧待填 (本轮注入 pass 随后补)
        long long ageSt = s_simSteps - w.step0;
        if (ageSt < 0) ageSt = 0;
        // (#2511) 边距覆盖本执行帧内传播量: kMaxSteps(3)×子步(≈⌈ws⌉ texel/步)
        // + stencil 1 texel; 不足则波前落在裁剪区外=环边缘残缺。
        const float margin = 4.0f + 3.0f * ceilf((std::min)(s_waveSpeed, 12.0f));
        const float r = w.r0 + s_waveSpeed * (float)ageSt + margin;
        const float cx = w.hu * resf, cy = w.hv * resf;
        const int ax0 = (int)(cx - r), ay0 = (int)(cy - r);
        const int ax1 = (int)(cx + r) + 1, ay1 = (int)(cy + r) + 1;
        if (ax0 < 0 || ay0 < 0 || ax1 > (int)s_res || ay1 > (int)s_res) {
            cross = true;
            break;
        }
        if (ax0 < x0) x0 = ax0;
        if (ay0 < y0) y0 = ay0;
        if (ax1 > x1) x1 = ax1;
        if (ay1 > y1) y1 = ay1;
    }
    if (cross || x0 > x1 || y0 > y1) {
        out->left = 0; out->top = 0; out->right = (int)s_res; out->bottom = (int)s_res;
        return true;
    }
    out->left = x0; out->top = y0; out->right = x1; out->bottom = y1;
    return true;
}

// 世界盒平流 rebase: |adv| 超过 8 texel 时整场平移, 采样偏移收回
void rebaseWorldAdv() {
    if (!s_worldOn || !s_psShift || !s_cbShift || s_res < 8) return;
    const float texelM = s_boxSize / (float)s_res;
    const float lim = texelM * 8.0f;
    if (std::fabs(s_worldAdv[0]) < lim && std::fabs(s_worldAdv[1]) < lim) return;
    const int sx = (int)std::floor(s_worldAdv[0] / texelM + 0.5f);
    const int sy = (int)std::floor(s_worldAdv[1] / texelM + 0.5f);
    if (sx == 0 && sy == 0) return;
    float cb[4] = { (float)sx / (float)s_res, (float)sy / (float)s_res, 0, 0 };
    // dst(uv)=src(uv-shiftUV): 内容沿 +adv 方向移动, 与消费端 xz-adv 对齐。
    // 波方程状态完整落在当前 read 缓冲 (R=height,G=velocity), 平移一次后
    // swap 即可; 再画一次会把已平移场再移一遍。
    drawQuadTo(s_heightRtv[s_write], s_res, s_res, s_psShift,
               s_heightSrv[s_read], nullptr, nullptr, nullptr, cb, sizeof(cb),
               nullptr, nullptr);
    std::swap(s_write, s_read);
    s_worldAdv[0] -= (float)sx * texelM;
    s_worldAdv[1] -= (float)sy * texelM;
}

// scissor: 低特效区域化仿真矩形 (只更新波区, stencil 邻域由 union 边距覆盖);
// nullptr = 全幅 (非低特效原语义)
// msk: #2988 仿真域 mask (null/srv=null → 整幅原语义: 无mask 或海洋模式)
void updateSim(float damp, float heightDamp, const D3D11_RECT* scissor,
               const SimMask* msk = nullptr) {
    CBUpdate cb = {};
    float d = 1.0f / (float)s_res;
    float speedScale = (std::min)(s_waveSpeed, 1.0f);
    cb.delta[0] = d * speedScale;
    // delta只控制采样平滑度不改变传播速度(数值验证确认), perspective扁椭圆由渲染层dHyDsy实现
    float stretch = s_worldOn ? 1.0f
        : (1.0f + 7.0f * (std::max)(0.0f, (std::min)(1.0f, s_perspective)));
    cb.delta[1] = (d / stretch) * speedScale;
    cb.damp = damp;
    // 高度耗散: damp 只衰减速度 g; 雨滴负高斯凹陷是准直流(h 偏移), 速度阻尼
    // 对其无效, 持续注入会使高度场直流分量无限堆积 → 满屏密集细小波纹。
    // 每步 h *= heightDamp, 与 vfxD 衰减速度联动映射 (锚点见 dampToHeightDamp):
    //   vfxD=0   (damp=1.0    "永不衰减") → hd=0.9990 半衰期~11.5s
    //   vfxD=0.6 (damp=0.995  标准)       → hd=0.9755 半衰期~0.48s
    //   vfxD=1.5 (damp=0.92   顶档)       → hd=0.9550 半衰期~0.25s
    // 雨滴负高斯凹陷的直流分量靠 hd 耗散; hd=0.999 时堆积时间常数~11.5s,
    // 属"永不衰减"档字面语义, 默认档 0.9755 下持续雨仍不堆积 (#9656 实测标定).
    cb.heightDamp = heightDamp > 0.0f ? heightDamp : dampToHeightDamp(damp);
    // #2514#11780 边缘吸收层 (风主令低中高全档去除边界反射; CLAMP边界=Neumann
    // 反射, 真实水面=辐射边界). 海洋模式不动 (WRAP环面周期=#2209 物理语义保留).
    if (s_worldOn) {
        cb.absorb[0] = 0.10f; cb.absorb[1] = 0.12f; // HPWater 海绵层: 盒边吸收
    } else if (weather::params().oceanEnabled) {
        cb.absorb[0] = 0.0f; cb.absorb[1] = 0.0f;   // 禁用 = 原语义
    } else {
        cb.absorb[0] = 0.04f; cb.absorb[1] = 0.10f; // 带宽4%HF域, 每步深度0.10
    }
    // #2514 细圈解析分支 (优先, 当前禁用 kRingAnalyticEnable=false): 每波独立
    // 解析波形逐像素Σ (线性系统解 = 各波解之和, 重叠区同值幂等) — PS 只对
    // 环带几何覆盖像素调用, 平地基底=执行帧开头 ClearRTV. 门=batchGateCommon
    // (低档+非海洋+宽限外); 解析 blob 缺失 → 回退下方全幅 quad 路径。
    // (#2532 已删) 环形波带传播 strip 分支 — 三重违约: ①环带尾缘 support=
    // ws·60·3·0.22 违反设计契约(波可见尾长=ws·kLowVisSteps, 带外 33% 幅值
    // 内容无 hd/damp 永久冻结=鬼影环); ②rIn/rOut 墙钟记账在慢机(WARP)上与
    // 实际波前脱纲; ③vs_ring 正圆几何无视渲染层透视。WARP 安装 UI"正圆巨大
    // 白线同心圆"直接根因。低档传播回归 #2511 验证过的 union-scissor 全幅
    // quad 路径 (调用方 lowUpdP = lowWaveUnion 仿真步记账, 覆盖=整波圆盘)。
    if (kRingAnalyticEnable && batchDropGate() && s_psRingAnalytic) {
        static bool s_groundSettled = false;   // 池空且地已平 = 收敛, 免重复 clear
        CBWaveBatch wb = {};
        int n = lowRingFill(wb);
        if (n > 0) {
            static const float kZero[4] = { 0.f, 0.f, 0.f, 0.f };
            g_dx11.context->ClearRenderTargetView(s_heightRtv[s_write], kZero);
            mapCB(s_cbWaveBatch, &wb, sizeof(wb));   // PS b0 / VS b1 = 同布局同缓冲
            drawRingStripsAnalytic(s_heightRtv[s_write], n);
            s_groundSettled = false;
        } else if (!s_groundSettled) {
            static const float kZero2[4] = { 0.f, 0.f, 0.f, 0.f };
            g_dx11.context->ClearRenderTargetView(s_heightRtv[s_write], kZero2);
            s_groundSettled = true;   // 收敛一次; 池再来波立即恢复绘制
        } else {
            return;   // 池空且已落地 = 无事可做 (闲置旁路另有 s_lowIdle)
        }
        std::swap(s_write, s_read);   // read = 结果缓冲 (ping-pong 协议与全幅一致)
        return;
    }
    // #10288 海洋模式: 传播 stencil 用环绕采样 (与消费域 WRAP 统一, 见
    // s_sampWrap 注释); 非海洋保持 CLAMP 边界反射 (原版 2D 语义)
    // #2988: mask 仿真域 = b1 + t1; 未启用不绑定 (HLSL 未绑定 cbuffer 恒零 →
    // useMask=0 → 整幅原语义; s_cbUpdMask 缺失同降级)
    ID3D11ShaderResourceView* updMaskSrv = nullptr;
    if (msk && msk->srv && s_cbUpdMask) {
        CBUpdateMask cm = {};
        cm.useMask = 1.0f;
        cm.maskAspect = msk->aspect;
        cm.maskMip = msk->mip;
        D3D11_MAPPED_SUBRESOURCE mp;
        if (SUCCEEDED(g_dx11.context->Map(s_cbUpdMask, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cm, sizeof(cm));
            g_dx11.context->Unmap(s_cbUpdMask, 0);
            updMaskSrv = msk->srv;
        }
    }
    ID3D11Buffer* maskCB = updMaskSrv ? s_cbUpdMask : nullptr;
    g_dx11.context->PSSetConstantBuffers(1, 1, &maskCB);
    drawQuadTo(s_heightRtv[s_write], s_res, s_res, s_psUpdate,
               s_heightSrv[s_read], updMaskSrv, nullptr, nullptr, &cb, sizeof(cb),
               (weather::params().oceanEnabled && !s_worldOn) ? s_sampWrap : nullptr, scissor);
    if (maskCB) {
        maskCB = nullptr;
        g_dx11.context->PSSetConstantBuffers(1, 1, &maskCB);
    }
    std::swap(s_write, s_read);
}

void applyRender(float perturbance, float perspective, const ImageXform& xf,
                 const Params& p, const D3D11_RECT* scissor = nullptr) {
    CBRender cb = {};
    float d = 1.0f / (float)s_res;
    cb.delta[0] = d;
    cb.delta[1] = d;
    // 高度场已是图片 UV, letterbox 比例恒为 1
    cb.containerRatio[0] = 1.0f;
    cb.containerRatio[1] = 1.0f;
    cb.perturbance = perturbance;
    // 渲染裁剪: 水面优先 (鼠标/水波发射器); 仅地面时用地面
    const bool waterOn = fxcurvemask::active(fxcurvemask::Slot::Ripple);
    const bool groundOn = fxcurvemask::active(fxcurvemask::Slot::Ground);
    const fxcurvemask::Slot renderSlot =
        waterOn ? fxcurvemask::Slot::Ripple : fxcurvemask::Slot::Ground;
    const bool maskOn = waterOn || groundOn;
    cb.useMask = maskOn ? 1.0f : 0.0f;
    cb.imageCenter[0] = xf.cx;
    cb.imageCenter[1] = xf.cy;
    cb.imageDisp[0] = xf.dw;
    cb.imageDisp[1] = xf.dh;
    cb.cosSin[0] = xf.cosR;
    cb.cosSin[1] = xf.sinR;
    cb.perspective = perspective;
    if (cb.perspective < 0.0f) cb.perspective = 0.0f;
    if (cb.perspective > 1.0f) cb.perspective = 1.0f;
    cb.aspect = xf.dw / (std::max)(xf.dh, 1e-4f);
    cb.screenSize[0] = (float)g_dx11.width;
    cb.screenSize[1] = (float)g_dx11.height;

    // 光照参数: 从 roll/pitch 计算 2D 光源方向
    {
        float rollRad = p.lightRoll * 3.14159265358979f / 180.0f;
        float pitchRad = p.lightPitch * 3.14159265358979f / 180.0f;
        // 水平方向投影: cos(roll) 决定 X, sin(roll) 决定 Y
        // 俯仰角影响光源高度: pitch=90°为水平光(最强高光), pitch=0°为顶光(弱高光)
        float pitchFactor = sin(pitchRad);
        cb.lightDirX = cos(rollRad) * pitchFactor;
        cb.lightDirY = sin(rollRad) * pitchFactor;
        // 归一化
        float dlen = sqrt(cb.lightDirX * cb.lightDirX + cb.lightDirY * cb.lightDirY);
        if (dlen > 1e-6f) { cb.lightDirX /= dlen; cb.lightDirY /= dlen; }
        else { cb.lightDirX = -0.6f; cb.lightDirY = 1.0f; } // 回退到原默认
        // 光照强度: 用 lightStr 的平方根做柔和过渡 (避免 lightStr=0 时硬切)
        cb.lightStr = p.lightStr;
        cb.ambientCoef = p.ambientCoef;
        cb.ambientLum = p.ambientLum;
    }
    // (#2564) hdrOut: 1=主RT线性光 — 高光加法感知匹配 (见 ps_render.hlsl)
    cb.hdrOut = dx11HdrOut() ? 1.0f : 0.0f;

    // 风生微波: 相位积分 (帧率无关) + 幅值/阵风一阶低通 (风起渐显/风停淡出)
    //   (公共骨架 windstate; 风向 τ=2.0s — 水面是大积分器, 随机风向每阵风
    //   重掷(周期~0.4s)时跳变互抵=净漂移读作自然风向渐变, 固定风向滑条跟随 ~2s)
    {
        double now = platformGetTime();
        float dt = windstate::step(s_wind, kWindRip, now, p.windAmp, p.gustAmp,
                                   p.windDirX, p.windDirY);
        s_turbPhase += dt;
        // 传给 shader
        cb.windDir[0] = s_wind.dirX;
        cb.windDir[1] = s_wind.dirY;
        cb.windAmp = s_wind.ampSmooth;
        cb.turbAmp = p.windTurb;
        cb.windPhase = s_wind.phase;
        cb.turbPhase = s_turbPhase;
        cb.gustAmp = s_wind.gustSmooth;
        // 无风保护: 幅值≈0 时清零方向 (shader 早退)
        if (cb.windAmp < 1e-4f) cb.windAmp = 0.0f;
        // [#2518诊断] 风微波链运行期数值 (2s节流, --log/--debug 可见)
        static double s_windDbgT = 0.0;
        if (logDebugEnabled() && now - s_windDbgT > 2.0) {
            s_windDbgT = now;
            diagLog("WINDDBG input=%.4f smooth=%.4f turb=%.2f gust=%.2f "
                    "cbAmp=%.4f dir=(%.3f,%.3f) phase=%.1f bakeN=%d res=%d\n",
                    p.windAmp, s_wind.ampSmooth, p.windTurb, p.gustAmp, cb.windAmp,
                    cb.windDir[0], cb.windDir[1], cb.windPhase, s_bakeExecCount, s_res);
        }
    }
    // #10112: 水波模式同用"水面线框边缘融合"滑条 (与海洋模式同一参数)
    cb.edgeFade = p.edgeFade;
    cb.advUV[0] = s_advAccum[0];   // #10288 涟漪HF平流偏移 (采样域偏移)
    cb.advUV[1] = s_advAccum[1];

    static float s_loggedPersp = -1.0f;
    static int s_loggedMask = -1;
    if (std::fabs(cb.perspective - s_loggedPersp) > 0.01f ||
        (int)cb.useMask != s_loggedMask) {
        s_loggedPersp = cb.perspective;
        s_loggedMask = (int)cb.useMask;
        diagLog("PERSP applyRender=%.3f aspect=%.3f mask=%.0f center=(%.1f,%.1f) disp=(%.1f,%.1f) %dx%d\n",
                cb.perspective, cb.aspect, cb.useMask,
                cb.imageCenter[0], cb.imageCenter[1],
                cb.imageDisp[0], cb.imageDisp[1],
                g_dx11.width, g_dx11.height);
    }

    ID3D11RenderTargetView* rtv = g_dx11.rtv;
    // #2419 风微波烘焙: 先烘(30Hz节流/无风跳过,共用本cb)再渲染 —
    // 渲染层 windRippleOffset 程序化(72hash/屏幕px)已改 windTex 1-tap 采样
    bakeWind(cb);
    if (analyticRenderGate()) {
        // (#2514 风主令#11787) 低档渲染strip: s_anBatch=frame()执行帧填好的细圈批 (单一来源)。
        // 无波=全平坦=RT本帧画面即正确输出 (零PS). pad0[0]=VS投影模式flag
        if (s_anN > 0) {
            s_anBatch.pad0[0] = 1.0f;
            mapCB(s_cb, &cb, sizeof(cb));                       // PS b0 + VS b2 = CBRender
            mapCB(s_cbWaveBatch, &s_anBatch, sizeof(s_anBatch));   // VS b1 (含flag)
            drawRingStripsRender(rtv, s_anN, maskOn ? fxcurvemask::srv(renderSlot) : nullptr);
        }
    } else {
        // #3082: mask bbox scissor — 波纹渲染写域裁到水面 mask AABB。
        // PS mask 门控对 mask 外像素全丢弃, 但写域全屏 = 白光栅化 4K 下
        // 40-70% 像素(#2281 P6 同款优化); bounds 光栅化后缓存, 拖图/改曲线
        // 时 boundsValid 失效自动回退全屏。外扩 32px 保守覆盖 mask 羽化带
        // (edgeFade 融合带宽, sky #3072③ scissor 底边暗线教训)。
        const D3D11_RECT* sc = scissor;
        D3D11_RECT maskRect{};
        if (!sc && maskOn) {
            float uMin, vMin, uMax, vMax;
            if (fxcurvemask::getBoundsUV(renderSlot, uMin, vMin, uMax, vMax)) {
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
                minX -= 32.0f; minY -= 32.0f; maxX += 32.0f; maxY += 32.0f;
                int cx0 = (std::max)(0, (int)floorf(minX));
                int cy0 = (std::max)(0, (int)floorf(minY));
                int cx1 = (std::min)(g_dx11.width, (int)ceilf(maxX));
                int cy1 = (std::min)(g_dx11.height, (int)ceilf(maxY));
                if (cx1 > cx0 && cy1 > cy0) {
                    maskRect.left = cx0; maskRect.top = cy0;
                    maskRect.right = cx1; maskRect.bottom = cy1;
                    sc = &maskRect;
                }
            }
        }
        drawQuadTo(rtv, g_dx11.width, g_dx11.height, s_psRender,
                   scenesnap::srv(), s_heightSrv[s_read],
                   maskOn ? fxcurvemask::srv(renderSlot) : nullptr,
                   s_windSrv,
                   &cb, sizeof(cb), nullptr, sc);
    }
    // (#2563) 扭曲输出写主 RT (不透明替换) → 共享快照失效同步: 有 scissor
    // (analytic ringBox) 按区域, 否则全屏 quad (PS mask 门控但写域=全屏)
    if (scissor) {
        const int dbox[4] = { (int)scissor->left, (int)scissor->top,
                              (int)scissor->right, (int)scissor->bottom };
        scenesnap::dirty(dbox);
    } else {
        scenesnap::dirtyAll();
    }

    // ── GL折射参数缓存 (main_dx11粒子帧经getWindParams拉取→GL) ──
    // 高度场不再回读: 鱼群折射直采GL自有水波sim (落点经转发钩子同源注入)
    g_windGl.perspective = cb.perspective;
    g_windGl.perturbance = perturbance;
    g_windGl.windDirX = cb.windDir[0]; g_windGl.windDirY = cb.windDir[1];
    g_windGl.windAmp = cb.windAmp;
    g_windGl.turbAmp = cb.turbAmp;
    g_windGl.windPhase = cb.windPhase; g_windGl.turbPhase = cb.turbPhase;
    g_windGl.gustAmp = cb.gustAmp;
}

} // namespace

// (注意: 本文件实现整体已在 namespace dx11ripples 内 — L43开, 文件尾L1240关)

// GL折射落点转发钩子 (dropSegAtImageUV末尾调用)
void setGlDropForward(GlDropForwardFn fn) {
    s_glForwardFn = fn;
}

WindParamsGL getWindParams() {
    return g_windGl;
}

// #3016 每帧注入粒子触水事件源 (physics CS 写的 waterEvents SRV) + kind策略;
// srv=nullptr (无粒子/无海洋分层) → 本帧不展开, 批 draw 沿用 CPU 落点。
void setParticleWaterEvents(void* eventsSrv, const WaterEvtPolicy& policy) {
    s_evtInSrv = (ID3D11ShaderResourceView*)eventsSrv;
    s_evtPolicy = policy;
    s_evtPending = s_evtInSrv != nullptr;
}

int precompileShaders() {
    return precompileShadersImpl();
}

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138) ----
static fcc::shaderbg::Gate s_bgGate;   // #3112 五件套样板闸
static int s_bgTriedGen = -1;

bool tryBeginBgCompile() { return s_bgGate.tryBegin(); }
void endBgCompile() { s_bgGate.end(); }

void ShaderBuild::release() {
    if (vs) vs->Release();
    if (psDrop) psDrop->Release();
    if (psUpdate) psUpdate->Release();
    if (psRender) psRender->Release();
    if (psCopy) psCopy->Release();
    if (psWind) psWind->Release();
    if (psDropBatch) psDropBatch->Release();     // #2514
    if (vsRing) vsRing->Release(); // #2514
    if (psRingAnalytic) psRingAnalytic->Release();  // #2514 细圈解析PS
    if (csDropEvents) csDropEvents->Release();      // #3016 事件展开CS
    if (psShift) psShift->Release();
    *this = ShaderBuild{};
}

// 任意线程: 收集源码快照(getSourceCopy 锁内拷贝)后**并行编译**产blob
// (#2349; 零设备Create*调用 — #2217/#2228铁律: Create*Shader与主线程
// Present并发在NVIDIA驱动有崩溃路径, Create*归主线程adoptShaders)。
// 失败保留旧 shader (含 CB/sampler)。
bool compileShadersBg(ShaderBuild& b) {
    if (!g_dx11.device) return false;
    std::string vsSrc, dropSrc, updSrc, renSrc, copySrc, windSrc;
    std::string vsRingSrc, dropBatchSrc, ringAnalyticSrc;  // #2514 环形波带VS + 批注入PS + 解析合成PS
    std::string evtCsSrc;      // #3016 粒子触水事件展开CS
    std::string shiftSrc;      // 世界盒平流 rebase
    if (!shaderMgr::getSourceCopy("hlsl/ripples/vs_top_left.hlsl", "ripples", vsSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ripples/ps_drop.hlsl", "ripples", dropSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ripples/ps_update.hlsl", "ripples", updSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ripples/ps_render.hlsl", "ripples", renSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ripples/ps_copy.hlsl", "ripples", copySrc) ||
        !shaderMgr::getSourceCopy("hlsl/ripples/ps_wind.hlsl", "ripples", windSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ripples/vs_ring.hlsl", "ripples", vsRingSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ripples/ps_drop_batch.hlsl", "ripples", dropBatchSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ripples/ps_ring_analytic.hlsl", "ripples", ringAnalyticSrc)) {
        dbgPrint("[ripples] 热重载bg: shader 源文件缺失\n");
        return false;
    }
    Dx11ShTask tasks[11];
    const bool hasEvtCs = shaderMgr::getSourceCopy(
        "hlsl/ripples/cs_drop_events.hlsl", "ripples", evtCsSrc);
    const bool hasShift = shaderMgr::getSourceCopy(
        "hlsl/ripples/ps_shift.hlsl", "ripples", shiftSrc);
    tasks[0].src = std::move(vsSrc);
    tasks[0].entry = "main"; tasks[0].target = "vs_5_0";
    tasks[1].src = std::move(dropSrc);
    tasks[1].entry = "main"; tasks[1].target = "ps_5_0";
    tasks[2].src = std::move(updSrc);
    tasks[2].entry = "main"; tasks[2].target = "ps_5_0";
    tasks[3].src = std::move(renSrc);
    tasks[3].entry = "main"; tasks[3].target = "ps_5_0";
    tasks[4].src = std::move(copySrc);
    tasks[4].entry = "main"; tasks[4].target = "ps_5_0";
    tasks[5].src = std::move(windSrc);
    tasks[5].entry = "main"; tasks[5].target = "ps_5_0";
    tasks[6].src = std::move(vsRingSrc);
    tasks[6].entry = "main"; tasks[6].target = "vs_5_0";
    tasks[7].src = std::move(dropBatchSrc);
    tasks[7].entry = "main"; tasks[7].target = "ps_5_0";
    tasks[8].src = std::move(ringAnalyticSrc);   // #2514 解析波形合成PS(细圈)
    tasks[8].entry = "main"; tasks[8].target = "ps_5_0";
    int nTasks = 9;
    if (hasEvtCs) {                              // #3016 粒子触水事件展开CS
        tasks[nTasks].src = std::move(evtCsSrc);
        tasks[nTasks].entry = "main"; tasks[nTasks].target = "cs_5_0";
        nTasks++;
    }
    const int shiftIdx = nTasks;
    if (hasShift) {
        tasks[nTasks].src = std::move(shiftSrc);
        tasks[nTasks].entry = "main"; tasks[nTasks].target = "ps_5_0";
        nTasks++;
    }
    std::vector<Dx11ShTask> tv(tasks, tasks + nTasks);
    std::vector<ID3DBlob*> blobs;
    if (!dx11CompileShadersParallel(tv, blobs)) {
        for (auto* p : blobs) if (p) p->Release();
        dbgPrint("[ripples] 热重载bg: shader 编译失败, 保留旧shader\n");
        return false;
    }
    b.release();
    b.vs = blobs[0];
    b.psDrop = blobs[1];
    b.psUpdate = blobs[2];
    b.psRender = blobs[3];
    b.psCopy = blobs[4];
    b.psWind = blobs[5];
    // #2514 环形波带VS + 批注入PS + 解析合成PS (可选加速: adoptShaders 单独 Create*, 失败仅降级)
    b.vsRing = blobs[6];
    b.psDropBatch = blobs[7];
    b.psRingAnalytic = blobs[8];
    b.csDropEvents = nullptr;
    b.psShift = nullptr;
    {
        int bi = 9;
        if (hasEvtCs && (int)blobs.size() > bi) b.csDropEvents = blobs[bi++];
        if (hasShift && (int)blobs.size() > bi) b.psShift = blobs[bi];
        (void)shiftIdx;
    }
    return true;
}

// 主线程: 换装(blob→Create*Shader+全成功才替换+建 CB/sampler;
// 失败/不完整自清保留旧)。(#2349) Create*收归主线程(#2217/#2228铁律)。
void adoptShaders(ShaderBuild& b) {
    if (!g_dx11.device || !b.vs || !b.psDrop || !b.psUpdate || !b.psRender ||
        !b.psCopy || !b.psWind) {
        dbgPrint("[ripples] 热重载: 换装产物不完整, 保留旧shader\n");
        b.release();
        return;
    }
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* psDrop = nullptr;
    ID3D11PixelShader* psUpdate = nullptr;
    ID3D11PixelShader* psRender = nullptr;
    ID3D11PixelShader* psCopy = nullptr;
    ID3D11PixelShader* psWind = nullptr;
    bool ok =
        SUCCEEDED(g_dx11.device->CreateVertexShader(
            b.vs->GetBufferPointer(), b.vs->GetBufferSize(), nullptr, &vs)) &&
        vs &&
        SUCCEEDED(g_dx11.device->CreatePixelShader(
            b.psDrop->GetBufferPointer(), b.psDrop->GetBufferSize(), nullptr,
            &psDrop)) &&
        psDrop &&
        SUCCEEDED(g_dx11.device->CreatePixelShader(
            b.psUpdate->GetBufferPointer(), b.psUpdate->GetBufferSize(),
            nullptr, &psUpdate)) &&
        psUpdate &&
        SUCCEEDED(g_dx11.device->CreatePixelShader(
            b.psRender->GetBufferPointer(), b.psRender->GetBufferSize(),
            nullptr, &psRender)) &&
        psRender &&
        SUCCEEDED(g_dx11.device->CreatePixelShader(
            b.psCopy->GetBufferPointer(), b.psCopy->GetBufferSize(), nullptr,
            &psCopy)) &&
        psCopy &&
        SUCCEEDED(g_dx11.device->CreatePixelShader(
            b.psWind->GetBufferPointer(), b.psWind->GetBufferSize(), nullptr,
            &psWind)) &&
        psWind;
    if (!ok) {
        if (vs) vs->Release();
        if (psDrop) psDrop->Release();
        if (psUpdate) psUpdate->Release();
        if (psRender) psRender->Release();
        if (psCopy) psCopy->Release();
        if (psWind) psWind->Release();
        b.release();
        dbgPrint("[ripples] 热重载: 主线程 Create 失败, 保留旧shader\n");
        return;
    }
    SAFE_RELEASE(s_vs);
    SAFE_RELEASE(s_psRender); SAFE_RELEASE(s_psUpdate);
    SAFE_RELEASE(s_psDrop); SAFE_RELEASE(s_psCopy);
    SAFE_RELEASE(s_psWind);
    s_vs = vs; s_psDrop = psDrop; s_psUpdate = psUpdate;
    s_psRender = psRender; s_psCopy = psCopy; s_psWind = psWind;
    // #2514 环形波带 VS + 批注入 PS Create* + 批 CB (可选加速: 任一缺失 =
    // s_batchResOk false → 各pass回退原全幅路径字节等效; Create*归主线程
    // #2217铁律; vs_ring 无 VB/IA — SV_VertexID 程序化)
    if (b.vsRing && !s_vsRing)
        g_dx11.device->CreateVertexShader(b.vsRing->GetBufferPointer(),
            b.vsRing->GetBufferSize(), nullptr, &s_vsRing);
    if (b.psRingAnalytic && !s_psRingAnalytic)   // #2514 细圈解析PS (可选, 缺失=降级批路径)
        g_dx11.device->CreatePixelShader(b.psRingAnalytic->GetBufferPointer(),
            b.psRingAnalytic->GetBufferSize(), nullptr, &s_psRingAnalytic);
    // #3016 粒子触水事件展开 CS + typed 落点槽/计数缓冲 + 参数 CB
    // (任一缺失 = s_evtResOk false → 事件不注入, CPU 落点批路径照常)
    // 两个阶段共享落点布局，热重载必须成对换装。
    ID3D11PixelShader* batch = nullptr;
    ID3D11ComputeShader* expand = nullptr;
    if (b.psDropBatch && SUCCEEDED(g_dx11.device->CreatePixelShader(
            b.psDropBatch->GetBufferPointer(), b.psDropBatch->GetBufferSize(), nullptr, &batch)) &&
        (!b.csDropEvents || SUCCEEDED(g_dx11.device->CreateComputeShader(
            b.csDropEvents->GetBufferPointer(), b.csDropEvents->GetBufferSize(), nullptr, &expand)))) {
        SAFE_RELEASE(s_psDropBatch);
        SAFE_RELEASE(s_csDropEvents);
        s_psDropBatch = batch;
        s_csDropEvents = expand;
    } else {
        SAFE_RELEASE(batch);
        SAFE_RELEASE(expand);
    }
    if (s_cbEvtExpand) {
        D3D11_BUFFER_DESC od = {};
        s_cbEvtExpand->GetDesc(&od);
        if (od.ByteWidth < sizeof(CBEvtExpand)) SAFE_RELEASE(s_cbEvtExpand);
    }
    if (!s_cbEvtExpand) {
        D3D11_BUFFER_DESC d = {}; d.ByteWidth = sizeof(CBEvtExpand);
        d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbEvtExpand);
    }
    if (b.psShift) {
        SAFE_RELEASE(s_psShift);
        g_dx11.device->CreatePixelShader(b.psShift->GetBufferPointer(),
            b.psShift->GetBufferSize(), nullptr, &s_psShift);
    }
    if (!s_cbShift) {
        D3D11_BUFFER_DESC d = {}; d.ByteWidth = 16;
        d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbShift);
    }
    if (!s_evtDropsBuf) {
        constexpr UINT maxDrops = 256;
        D3D11_BUFFER_DESC d = {}; d.ByteWidth = maxDrops * 16; d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        g_dx11.device->CreateBuffer(&d, nullptr, &s_evtDropsBuf);
        if (s_evtDropsBuf) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sr = {};
            sr.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            sr.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            sr.Buffer.FirstElement = 0; sr.Buffer.NumElements = maxDrops;
            g_dx11.device->CreateShaderResourceView(s_evtDropsBuf, &sr, &s_evtDropsSrv);
            D3D11_UNORDERED_ACCESS_VIEW_DESC ur = {};
            ur.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ur.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            ur.Buffer.FirstElement = 0; ur.Buffer.NumElements = maxDrops;
            g_dx11.device->CreateUnorderedAccessView(s_evtDropsBuf, &ur, &s_evtDropsUav);
        }
    }
    if (!s_evtCntBuf) {
        D3D11_BUFFER_DESC d = {}; d.ByteWidth = 4 * 4; d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        g_dx11.device->CreateBuffer(&d, nullptr, &s_evtCntBuf);
        if (s_evtCntBuf) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sr = {};
            sr.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            sr.Format = DXGI_FORMAT_R32_UINT;
            sr.Buffer.FirstElement = 0; sr.Buffer.NumElements = 4;
            g_dx11.device->CreateShaderResourceView(s_evtCntBuf, &sr, &s_evtCntSrv);
            D3D11_UNORDERED_ACCESS_VIEW_DESC ur = {};
            ur.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ur.Format = DXGI_FORMAT_R32_UINT;
            ur.Buffer.FirstElement = 0; ur.Buffer.NumElements = 4;
            g_dx11.device->CreateUnorderedAccessView(s_evtCntBuf, &ur, &s_evtCntUav);
        }
    }
    if (!s_cbWaveBatch) {
        D3D11_BUFFER_DESC d = {}; d.ByteWidth = sizeof(CBWaveBatch);
        d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbWaveBatch);
    }
    if (!s_cbDropBatch) {
        D3D11_BUFFER_DESC d = {}; d.ByteWidth = sizeof(CBDropBatch);
        d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbDropBatch);
    }
    if (!s_cbFlags) {
        D3D11_BUFFER_DESC d = {}; d.ByteWidth = sizeof(CBFlags);
        d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbFlags);
    }
    s_batchResOk = s_vsRing && s_psDropBatch && s_cbWaveBatch &&
                   s_cbDropBatch && s_cbFlags;
    s_evtResOk = s_csDropEvents && s_cbEvtExpand && s_evtDropsSrv &&
                 s_evtDropsUav && s_evtCntSrv && s_evtCntUav;   // #3016
    b.release();   // blob 使命完成(对象已建), 全量释放
    s_shaderGen = (int)shaderMgr::version();

    if (!s_cb) {
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = sizeof(CBRender); // 含光照+风生微波+平流偏移 (144B)
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cb);
    }
    if (!s_cbUpdMask) {   // #2988 ps_update b1 (仿真域mask)
        D3D11_BUFFER_DESC d = {};
        d.ByteWidth = sizeof(CBUpdateMask);
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&d, nullptr, &s_cbUpdMask);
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
        sdMask.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; // 柔边 mask 需线性采样
        sdMask.AddressU = sdMask.AddressV = sdMask.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sdMask.MaxLOD = D3D11_FLOAT32_MAX;   // #2192: MaxLOD=0钳死mask mip采样
        g_dx11.device->CreateSamplerState(&sdMask, &s_sampMask);
    }
    if (!s_sampWrap) {
        // #10288 海洋模式模拟域环绕: 传播 stencil 跨 HF 域边界回卷 — 与
        // 消费端 WRAP(-adv 采样)语义统一。旧 CLAMP=边界反射, HF[1-ε]与
        // HF[ε]内容从不交换, 消费端 WRAP 强拼 = 法线不连续亮线随 adv 扫屏
        // (「海洋分裂线随水流移动」根因)。非海洋模式保持 CLAMP (无平流,
        // 边缘反射=原版 2D 语义, 缝钉在图片边缘不可见)。
        D3D11_SAMPLER_DESC sdW = {};
        sdW.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sdW.AddressU = sdW.AddressV = sdW.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        sdW.MaxLOD = D3D11_FLOAT32_MAX;
        g_dx11.device->CreateSamplerState(&sdW, &s_sampWrap);
    }
    if (!s_rs) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.ScissorEnable = TRUE;   // 低特效区域渲染 (drawQuadTo 恒设 scissor rect)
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
    dbgPrint("[ripples] 热重载: shader 重建成功\n");
}

// 首编后台派发: 主线程 ensureShaders/warmUp 发现无可用 shader 时调用。
void kickBgCompile() {
    fcc::shaderbg::kick<ShaderBuild>(s_bgGate, s_bgTriedGen, compileShadersBg,
                                     adoptShaders);
}

void warmUpForFirstFrame() {
    if (!g_dx11.device || !g_dx11.context) return;
    double t0 = platformGetTime();
    kickBgCompile();   // #10138 首编后台派发(主线程不再同步编译)

    // #2429续5: 预热即按当前档位判定低特效 — pickRes/oceanResCap 的分辨率
    // 分支依赖 s_lowMode, 预热与 frame 必须同档, 否则首帧换档重建纹理卡顿
    s_lowMode = (aq::effectiveMode() == (int)aq::Mode::Low);

    // 必须与 frame() 同一套分辨率启发式, 否则首帧会从 256 升到 512/1024 重建纹理 → 出图后巨卡
    // UI 默认 vfxA≈0.30 → dropRadius≈8.6px; 若按 20px 预热会严重低估 res
    ImageXform xf = makeImageXform();
    float L = 1.0f;
    if (xf.ok)
        L = (std::max)(xf.dw, xf.dh);
    else if (g_dx11.width > 0 && g_dx11.height > 0)
        L = (float)(std::max)(g_dx11.width, g_dx11.height);

    float radiusPx = 20.0f;
    bool gotR = false;
    if (particles::g_particleSystem) {
        for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
            const auto& e = particles::g_particleSystem->getEmitter(i);
            if (e.emitRate <= 0.0f) continue;
            if (e.type != (int)particles::ParticleType::Ripple &&
                e.type != (int)particles::ParticleType::Splash)
                continue;
            float r = 6.8f * e.vfxA;
            if (!gotR || r < radiusPx) {
                radiusPx = r;
                gotR = true;
            }
        }
    }
    if (particles::g_particleUI) {
        int st = particles::g_particleUI->selectedType();
        if (st == (int)particles::ParticleType::Ripple ||
            st == (int)particles::ParticleType::Splash) {
            float a = 0.f, b = 0.f, c = 0.f, d = 0.f, e = 0.f, f = 0.f;
            particles::g_particleUI->ripplePanelVfx(a, b, c, d, e, f);
            radiusPx = 6.8f * a;
        }
    }
    if (!gotR)
        radiusPx = 5.0f; // 无 emitter 时保守小半径 → 预热到真实升档 res, 避免出图后重建
    if (radiusPx < 0.5f) radiusPx = 0.5f;

    // 与 frame() 同一套 pickRes (cap=0 特效:高 → 1:1 像素对齐档),
    // 防止首帧从低档升到 1:1 重建纹理 → 出图后巨卡。
    float speedComp = 1.0f;
    int res = oceanResCap(pickRes(L, radiusPx, speedComp));
    ensureHeight((std::max)(64, res));

    // 全屏场景快照也要预先建好 (captureScene 首调同样会卡)
    if (g_dx11.width > 0 && g_dx11.height > 0)
        scenesnap::srv();   // (#2563) 共享快照预热 (幂等)

    // #2419 风微波烘焙纹理预建 (4MB 一次性, 防风起首帧建纹理卡顿)
    ensureWindTex();

    dbgPrint("[ripples] warmUp: %.1fms res=%d rad=%.1f scene=%dx%d L=%.0f\n",
             (platformGetTime() - t0) * 1000.0, res, radiusPx,
             g_dx11.width, g_dx11.height, L);
}

bool shouldRun() {
    // 特效级别=无 — 水波全禁
    if (aq::effectsDisabled()) return false;
    // 海洋水体模式 (#9656三轮): 海洋开启+水面mask → 高度场常驻 (鼠标
    // 轨迹波/雨雹冲击供 ocean interactionRipple 采样; 旧版需雨发射器才
    // 跑仿真 = 海洋模式下鼠标波纹完全无响应的根因)
    if (weather::params().oceanEnabled &&
        fxcurvemask::active(fxcurvemask::Slot::Ripple))
        return true;
    // (#2425) 粒子系统不可用(快速渲染模式 VM 禁用粒子 init, 见
    // kickParticleInitAsync)时: 水面 mask 激活即跑 — 2D 水波是轻量后处理
    // (高度场+扭曲 pass), 不依赖粒子系统; 参数由调用方用 Params 默认值。
    // 正常机器上 mask 激活 ⇒ ensureWaterRippleParticle 恒自动建 Ripple
    // emitter, 行为与原 emitter 扫描路径等价 (#10446: 无 mask 不跑)。
    if (!particles::g_particleUI || !particles::g_particleSystem)
        return fxcurvemask::active(fxcurvemask::Slot::Ripple);
    // 多 slot: 扫描全部emitter判定 (水面自动补的水波可能在其它槽)
    bool hasWeather = false;
    for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
        const auto& e = particles::g_particleSystem->getEmitter(i);
        if (e.emitRate <= 0.0f) continue;
        if (e.type == (int)particles::ParticleType::Ripple ||
            e.type == (int)particles::ParticleType::Splash) {
            // #10446 风主令: 不存在水面线框 → 水波特效删除。水波粒子
            // (含旧sidecar残留slot)仅在水面mask(水面线框并集)激活时驱动
            // 高度场; 无mask时不回退"全图水波"旧语义。不提前return —
            // 同帧继续扫雨/雹发射器(地面mask路径照常)。
            if (fxcurvemask::active(fxcurvemask::Slot::Ripple))
                return true;
            continue;
        }
        // 雨丝/冰雹冲击: 水面或地面 mask 任一即可驱动高度场
        if (e.type == (int)particles::ParticleType::Rain ||
            e.type == (int)particles::ParticleType::SnowHail)
            hasWeather = true;
    }
    return hasWeather &&
           (fxcurvemask::active(fxcurvemask::Slot::Ripple) ||
            fxcurvemask::active(fxcurvemask::Slot::Ground));
}

void frame(float mouseX, float mouseY, bool inside, bool buttonDown, const Params& p) {
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;

    // 低特效模式判定 (每帧刷新); (#2511) 记录入档时刻 — 高档期注入的遗留
    // 波不在池内, 空池跳过仿真会将其冻结在原幅值, 宽限期内全幅衰减到 0
    {
        const bool lowNow = (aq::effectiveMode() == (int)aq::Mode::Low);
        if (lowNow && !s_lowMode) {
            s_lowEnterT = platformGetTime();
            s_lowEnterStep = s_simSteps;   // (#2532) 宽限收口的仿真步基准
        }
        if (!lowNow && s_lowMode) s_lowEnterT = -1.0;
        s_lowMode = lowNow;
    }

    // 水波帧处理频率节流 — captureScene(全屏CopyResource)+applyRender
    // (全屏扭曲PS pass) 与渲染帧率 1:1, 无限帧率下(1000-4000fps)每秒上千次
    // 全屏 pass 是帧率瓶颈 (全屏1:1档实测仅~1000fps, 窗口档4000+)。
    // 节流到 maxHz 后: 波场仍以 kSimHz=60Hz 固定步长推进 (s_simAccum 跨节流
    // 间隔正确累积, kMaxSteps=3 catch-up, 波速不变), 仅 capture/扭曲渲染降频。
    // 跳帧副作用均安全: 待触发落点(triggerTime)/鼠标轨迹线段(s_dropU基准点)
    // 在下个执行帧统一补处理; s_simLastTime 只在执行帧更新, dt 累积正确。
    // ★跳帧时 blit 上次扭曲画面回 RT (blitDispFrame) — 水波是不透明替换写回,
    //   直接跳过会"扭曲/干净画面"以 maxHz 交替闪烁 (实测疯狂闪烁)。
    // Env FCC_RIPPLE_MAX_HZ: 默认120; >0=上限频率(封顶1000防呆); ≤0=水波处理
    // 完全禁用。与 GL 侧粒子水波 rippleStepSim 同名同语义, 统一控制。
    static float s_maxHz = -1.0f;
    if (s_maxHz < 0.0f) {
        s_maxHz = 120.0f;
        const char* e = fcc::envGet("FCC_RIPPLE_MAX_HZ");
        if (e && e[0]) {
            float v = (float)atof(e);
            s_maxHz = (v > 0.0f) ? (std::min)(v, 1000.0f) : 0.0f;
        }
    }
    if (s_maxHz <= 0.0f) return;
    // #9656十一轮: 点击上升沿锁存(每渲染帧检测, 节流执行帧消费) — 根治
    // "点击大概率无效": 低帧率/节流间隔内完成的快点击(按下+释放都在帧
    // 间隙)被节流早退跳过, 执行帧只看到未按下=边沿丢失; 卡顿环境帧间隔
    // 50ms+ 尤甚. 锁存点击时刻屏幕坐标, 执行帧独立判定落点(不依赖
    // onImage 传递链).
    static bool s_clickLatch = false;
    static float s_latchX = 0.0f, s_latchY = 0.0f;
    static bool s_lbPrev = false;
    if (buttonDown && !s_lbPrev) {
        s_clickLatch = true;
        s_latchX = mouseX;
        s_latchY = mouseY;
    }
    s_lbPrev = buttonDown;
    static double s_frameLastT = -1.0;
    const double tNow = platformGetTime();
    // 低特效执行帧 30Hz (模拟仍 60Hz 步进)
    double execMinDt = s_lowMode
        ? (std::max)(1.0 / (double)s_maxHz, 1.0 / kLowExecHz)
        : 1.0 / (double)s_maxHz;
    // (#3446) 节能档水波由上方触发帧门冻结(与海洋一致), execMinDt仅节流动态档。
    // (#3024) 视图变化(缩放/平移/旋转动画)强制执行帧: 跳帧 blitDispFrame 铺回的
    // disp 缓存是上次执行帧的旧视图(旧图片范围) — 滚轮缩放期间整屏盖回本帧新
    // 画面 = 图片外围严重残留。视图静止时铺回与执行帧画面视觉恒等(原节流语义
    // 不变); 视图变化帧跳过节流直接完整执行(缓存随执行帧刷新)。
    bool viewChanged = false;
    if (s_dispViewValid) {
        ImageXform xfNow = makeImageXform();
        viewChanged = xfNow.ok &&
            (std::fabs(xfNow.cx - s_dispView[0]) > 0.05f ||
             std::fabs(xfNow.cy - s_dispView[1]) > 0.05f ||
             std::fabs(xfNow.dw - s_dispView[2]) > 0.05f ||
             std::fabs(xfNow.dh - s_dispView[3]) > 0.05f ||
             std::fabs(xfNow.cosR - s_dispView[4]) > 1e-4f ||
             std::fabs(xfNow.sinR - s_dispView[5]) > 1e-4f);
    }
    // 节能档粒子仍在更新，触水事件只在下一次物理清零前有效。
    const bool rippleGateOk = dynmode::isStatic()
        ? dynmode::lineFxUpdateGate()
        : dynmode::consumeRenderTrigger() || particleWavesActive();
    if (!viewChanged && s_frameLastT >= 0.0 && dynmode::oceanSkyGated() &&
        !rippleGateOk) {
        s_simLastTime = tNow;
        // (#3447) 静态/节能冻结档不铺回disp缓存: 水波整段冻结(非节流), 无"扭曲/
        // 干净交替闪烁"需铺回; 铺回反而以陈旧快照盖水域mask bbox(上半img3d活体)
        // →接缝撕裂(#3446遗留)。移除后水域显img3d活体底图(与上半一致), 与直接
        // 启动态(s_dispValid=0无blit)趋同。动态档节流blit(下方)不受影响。
        return;
    }
    // 粒子批与本帧显示的粒子纹理配对，不能推迟到下一次水波更新。
    if (!s_evtPending && !viewChanged && s_frameLastT >= 0.0 && (tNow - s_frameLastT) < execMinDt) {
        blitDispFrame();   // 铺回上次扭曲画面, 消除闪烁 (视图静止=视觉恒等)
        return;
    }
    s_frameLastT = tNow;

    // 低特效闲置旁路: 最后注入超 kLowIdleAfterSec 且波池已空(=最老波龄已过
    // kLowVisSteps 仿真步, 场低于可见阈值, 此时 clearHeightField 不产生可见
    // 跳变; 池空残留仍可见时清场=跳变源, #2532 步数记账保证任何帧率下成立)
    // 且无待处理波源 → 清场
    // 并跳过全部 GPU 工作; 唤醒条件 = 待处理落点 / 点击锁存 / 鼠标位移 >4px
    {
        static float s_lowBypMx = -1e9f, s_lowBypMy = -1e9f;
        const bool wake = s_evtPending || !s_pendingDrops.empty() || s_clickLatch ||
                          (std::fabs(mouseX - s_lowBypMx) +
                           std::fabs(mouseY - s_lowBypMy)) > 4.0f;
        s_lowBypMx = mouseX;
        s_lowBypMy = mouseY;
        const double idleFor =
            s_lowHadInject ? (tNow - s_lowLastInjectT) : 1e9;
        // #2429续2: 波池非空=有波在寿命期内显示中, 物理上不允许清场
        // (冰雹4.2/s÷30Hz消费≈87%执行帧队列瞬时空→wake失效, 曾导致
        // 衰减中的波被抹零="经常完全没有")
        if (s_lowMode && !wake && idleFor > kLowIdleAfterSec && s_lowPoolN == 0) {
            if (!s_lowIdle) {
                dbgPrint("[ripples#2429] 闲置旁路: 波源静默>%.1fs, 清场\n",
                         kLowIdleAfterSec);
                clearHeightField();
                s_lowIdle = true;
            }
            return;
        }
        if (s_lowMode && s_lowIdle) {
            s_lowIdle = false;
            s_simLastTime = tNow;   // 重置模拟钟防 catch-up 跳变
            dbgPrint("[ripples#2429] 唤醒: 恢复管线\n");
        }
    }

    if (!ensureShaders()) return;

    ImageXform xf = makeImageXform();
    if (!xf.ok) return;

    updateWorldBox();

    const float L = (std::max)(xf.dw, xf.dh);

    float radiusPx = p.dropRadiusPx >= 0.0f ? p.dropRadiusPx : 20.0f;
    // 统一档位选择 — cap>0(低/中/自动降级): 原 256/512/1024 档;
    // cap==0(特效:高/自动全开): res=1:1 显示像素对齐 (与 warmUpForFirstFrame 同源)
    float speedComp = 1.0f;
    int res = oceanResCap(pickRes(L, radiusPx, speedComp, p.resolution));
    if (s_worldOn) {
        // 世界盒分辨率与图片尺寸解耦: 1024² 覆盖 ~100–320m 交互域
        res = 1024;
        int cap = aq::rippleResCap();
        if (cap > 0 && res > cap) res = cap;
        speedComp = 1.0f;
    }
    // #3074 诊断: res=64档溯源 (pickRes链逐值; 2s节流)
    {
        static double s_resDiagT = 0.0;
        if (logDebugEnabled()) {
            double nwD = platformGetTime();
            if (nwD - s_resDiagT > 2.0) {
                s_resDiagT = nwD;
                dbgPrint("[ripples#3074] resDiag: L=%.0f r=%.1f pRes=%d pick=%d sRes=%d low=%d cap=%d oEn=%d supp=%d ws=%.2f sub=%d\n",
                         L, radiusPx, p.resolution, res, s_res,
                         (int)s_lowMode, aq::rippleResCap(),
                         (int)weather::params().oceanEnabled, (int)s_renderSuppressed,
                         s_waveSpeed, s_lastSubSteps);
            }
        }
    }
    if (!ensureHeight((std::max)(64, res))) return;

    // (#2514 风主令#11787) 低档解析渲染模式 — capture/渲染/缓存三pass区域化收紧到细圈bbox;
    // 与 updateSim 解析分支同门 (frame内门控单调: 宽限只进不出, 批路径优先不会倒挂)
    const bool analyticRender = analyticRenderGate();
    // (#3024三轮·架构) 效果域区域化推广全档 — 旧中高档 applyRender(ps_render
    // 全屏 quad 不透明替换写回: 域外像素写 plain=快照恒等拷贝) + blitDispFrame
    // (跳帧整屏 CopyResource 铺回) 都是「全屏不透明写回」: 输出正确性完全依赖
    // 快照/disp 缓存新鲜度, 任何失效路径漏检(视图/内容/档位切换/早退帧)都把
    // 陈旧画面整屏写回 = 滚轮缩放图片外围嵌套残留(风主三轮复现实证)。架构
    // 原则: 写域=效果域 — 水波只允许写水面/地面 mask bbox(∩屏), 域外像素
    // 永不触碰(底图本帧内容恒正确; 域外 plain 写回本就是恒等操作, 区域化视觉
    // 零差异), 域内最坏陈旧 ≤1 执行帧(8ms)自愈 — 陈旧写回破坏半径从整屏收敛
    // 到水域 bbox, 与快照协议/缓存失效彻底解耦。
    // lowFxRegion=水面优先/地面 mask bbox→屏(无 mask 返回 false=整幅回退,
    // 仅 shouldRun 门控瞬时翻转的过渡帧可达)。
    int lowReg[4];
    const bool lowRegOk = lowFxRegion(lowReg);
    const int* capBox = nullptr;
    D3D11_RECT lowSc;
    const D3D11_RECT* scPtr = nullptr;
    int capBoxArr[4];
    if (lowRegOk) {
        lowSc = {lowReg[0], lowReg[1], lowReg[2], lowReg[3]};
        scPtr = &lowSc;
        // 捕获外扩 halo: 折射采样越出波区时的 sceneTex 余量
        capBoxArr[0] = (std::max)(0, lowReg[0] - 16);
        capBoxArr[1] = (std::max)(0, lowReg[1] - 16);
        capBoxArr[2] = (std::min)((int)g_dx11.width, lowReg[2] + 16);
        capBoxArr[3] = (std::min)((int)g_dx11.height, lowReg[3] + 16);
        capBox = capBoxArr;
    }
    // (#2514 风主令#11787) 解析模式的场景捕获延迟到执行帧细圈批确定后 (render段, 区域化);
    // 无波=全域平坦=本帧画面即正确输出 → capture/渲染/缓存三pass全跳
    if (!analyticRender && !s_renderSuppressed && !captureScene(capBox)) return;

    s_perspective = p.perspective;
    if (s_perspective < 0.0f) s_perspective = 0.0f;
    if (s_perspective > 1.0f) s_perspective = 1.0f;
    // 换档补偿 — res 变化时保持屏幕波速一致 (升档×res/heuristic, 降档×cap/res)
    s_waveSpeed = (std::max)(0.01f, p.waveSpeed * speedComp);

    // #9745(十四轮b) 海洋模式交互波速度基准; #2984(风主令#15190) 改为色散比例式:
    //   c_interaction = c_main × sqrt(λ_interaction / λ_main)
    // 深水色散 c=√(gλ/2π) ⟹ c∝√λ; 旧实现取 c_main (同屏等速) 让短波涟漪与
    // 长浪同速违背色散 — 现交互波按自身波长相对主波自然变慢。
    // c_main = c0: 有限水深色散 ω=√(g·k·tanh(k·D)), D=6m (#9743 十五轮与
    // ps_ocean gerstnerWaves 同源), λ_main = op.waveLength (谱峰波长)。
    // λ_interaction = 2π·σm: σm=注入扰动 e^-1 半径, 高斯扰动谱主波数 k≈1/σ
    // ⟹ 特征波长 2πσ; σm 与 injectDrop #10283 世界恒定半径换算同式
    // (σm = dropRadiusPx·0.65/20 — 海洋无发射器默认 dropRadiusPx=8 → σm=0.26m,
    //  发射器路径 =6.8·vfxA), 扰动尺度滑条改半径即改交互波速。
    // 世界→图片换算不变 (xzW = 4.5·rd.xz/(-rd.y) 与 camH 无关):
    //   水域中点俯角 P = (horizonV-1)/2·fovV → u 方向尺度
    //   Su = 4.5·cos(P)·fovH/(-sin(P))  [xzW/图u]  (skImageUVToRay 同投影)
    // → ws = c_int·res/(60·Su) · 用户涟漪滑条相对倍率(默认 vfxF0.6×2.5=1.5)。
    // 实测(#2984 debug-server, L0=8m/waveSpeed0.5/dropRadiusPx=8/hzv≈0.35/
    // res1024): c0=1.77 m/s, λr=1.63m → c_int=0.80 m/s, ws=0.46 texel/步
    // (旧同屏等速同参数 ws≈1.0) — 短波涟漪按色散显著慢于长浪。
    if (weather::params().oceanEnabled &&
        fxcurvemask::active(fxcurvemask::Slot::Ripple)) {
        const float fovV = weather::params().fovVRad();  // #2412 相机视角(=dx11_ocean同源)
        float asp = xf.dw / (std::max)(xf.dh, 1e-4f);
        float fovH = proj::fovFromVFov(fovV, asp);
        float hzv = s_evtPolicy.horizonV;   // #3016 锚=海洋几何地平线(与渲染/粒子链同源)
        if (hzv < 0.0f) hzv = 0.0f;
        if (hzv > 0.92f) hzv = 0.92f;
        float pitch = (hzv - 1.0f) * 0.5f * fovV;         // 水域中点俯角(<0)
        float sp = sinf(pitch);
        if (sp < -1e-3f) {
            float Su = 4.5f * cosf(pitch) * fovH / (-sp);
            const weather::Params& op = weather::params();
            // 有限水深色散 (#9743 十五轮与 ps_ocean gerstnerWaves 同源):
            // ω=√(g·k·tanh(k·D)), D=6m — 主波长≥13m 时 tanh≈1 与旧深水式
            // 差<1%, 长波档(L>25m)修正最多 (相位速度显著低于深水)
            float lamMain = (std::max)(op.waveLength, 1.0f);
            float kp = 6.28318f / lamMain;
            float wp = sqrtf(9.81f * kp * tanhf(kp * 6.0f));
            float c0 = wp / kp * (std::max)(op.waveSpeed, 0.05f);   // 主波速 m/s
            // #2984 交互波长 λr = 2π·σm (σm=注入扰动半径, 与 injectDrop #10283
            // 世界恒定 σ 标定同式) → 交互波速 c_int = c0 × √(λr/λ_main)
            // (低档海洋禁用时注入半径停留在图片域, σm 按此标定为近似 — 与旧对齐同精度)
            float sigM = (std::max)(radiusPx, 1.0f) * (0.65f / 20.0f);
            float lamR = 6.28318f * sigM;
            float cInt = c0 * sqrtf(lamR / lamMain);
            // 涟漪滑条相对倍率: 基准=vfxF默认0.6→1.5; 无 emitter 时 Params
            // 默认 1.0 (非用户意图) → max(.,1.0) 保满速对齐, 显式调低仍生效
            float rel = (std::max)(p.waveSpeed, 1.0f) / 1.5f;
            if (rel > 3.0f) rel = 3.0f;
            float wsAlign;
            if (s_worldOn && s_boxSize >= 1.0f) {
                const float texelM = s_boxSize / (float)s_res;
                wsAlign = cInt / (60.0f * (std::max)(texelM, 1e-4f)) * rel;
            } else {
                wsAlign = cInt * (float)s_res / (60.0f * Su) * rel;
            }
            if (wsAlign < 0.05f) wsAlign = 0.05f;
            // #2429续2: 低特效子步上限 12→3 — 1:1全分辨率档满池波union≈全屏,
            // psUpdate 12子步×60Hz 会到老版50%+; cap3 波前3s扩~540px 观感足解
            const float wsCap = s_lowMode ? 3.0f : 12.0f;
            if (wsAlign > wsCap) wsAlign = wsCap;
            s_waveSpeed = wsAlign;
            static float s_dbgWs = -1.0f;
            if (std::fabs(wsAlign - s_dbgWs) > 0.25f) {
                s_dbgWs = wsAlign;
                dbgPrint("[ripples] oceanDispSpeed ws=%.2f (c0=%.2f lamR=%.2f/lamM=%.1f "
                         "cInt=%.2f Su=%.1f res=%d)\n",
                         wsAlign, c0, lamR, lamMain, cInt, Su, s_res);
            }
        }
    }

    {
        static int s_prevMaskOn = -1;
        int maskOn = (fxcurvemask::active(fxcurvemask::Slot::Ripple) ||
                      fxcurvemask::active(fxcurvemask::Slot::Ground))
                         ? 1
                         : 0;
        if (s_prevMaskOn >= 0 && maskOn != s_prevMaskOn) {
            float clear[4] = {0, 0, 0, 0};
            if (s_heightRtv[0]) g_dx11.context->ClearRenderTargetView(s_heightRtv[0], clear);
            if (s_heightRtv[1]) g_dx11.context->ClearRenderTargetView(s_heightRtv[1], clear);
            diagLog("WATER-MASK clearHF %d -> %d\n", s_prevMaskOn, maskOn);
        }
        s_prevMaskOn = maskOn;
    }

    {
        static float s_prevPersp = -1.0f;
        if (s_prevPersp < 0.0f)
            s_prevPersp = s_perspective;
        if (std::fabs(s_perspective - s_prevPersp) > 0.04f) {
            float clear[4] = {0, 0, 0, 0};
            if (s_heightRtv[0]) g_dx11.context->ClearRenderTargetView(s_heightRtv[0], clear);
            if (s_heightRtv[1]) g_dx11.context->ClearRenderTargetView(s_heightRtv[1], clear);
            diagLog("PERSP clearHF %.3f -> %.3f\n", s_prevPersp, s_perspective);
            s_prevPersp = s_perspective;
        }
    }

    // strengthScale=0 → 无涟漪 (禁止回退成 1.0)
    float strengthMul = p.strengthScale >= 0.0f ? p.strengthScale : 1.0f;
    const float moveStr = kMoveStrength * strengthMul;
    const float clickStr = kClickStrength * strengthMul;
    float damp = p.damp;
    if (damp < 0.90f) damp = 0.90f;
    if (damp > 1.0f) damp = 1.0f;
    // (#2511 风主令) 低特效: 衰减速度参数 vfxD < 1.0 时实际按 1.0 用 —
    // vfxD→damp 映射(main_dx11): x≤0.6 线性 1.0→0.995, 0.6~1.5 线性
    // 0.995→0.92 → vfxD=1.0 ↔ damp=0.96167, 即低档 damp 上限钳到 0.96167
    // (hd=0.972, 最强波折射可见期 ~3.9s < 池窗口 5s, 无跳变保持);
    // vfxD=0(永不衰减)在低档同样落此曲线 = 波寿命有界, 配合池配额控成本
    if (s_lowMode && damp > 0.96167f) damp = 0.96167f;
    const float dropSpacingUV = (std::max)((std::max)(radiusPx, 0.5f) * 1.5f, 12.0f) / L;
    // 线段轨迹最小触发位移 (图片UV) — 0.75 texel:
    // 静止/亚像素抖动不空转 GPU; 任何可感知移动立即整段触发 → 连续无缝
    const float kMoveSegMinUV = 0.75f / (std::max)(L, 1.0f);

    float mu = 0, mv = 0;
    const bool onImage = inside && screenToImageUV(xf, mouseX, mouseY, mu, mv);
    // 半径/强度≈0: 仍推进仿真与折射, 但不写新落点
    const bool allowNewDrops = (radiusPx >= 0.05f && strengthMul >= 1e-4f);

    double now = platformGetTime();
    if (s_simLastTime <= 0.0) s_simLastTime = now;
    double frameDt = now - s_simLastTime;
    s_simLastTime = now;
    if (frameDt < 0.0) frameDt = 0.0;

    // 软重置: 在持续期内用强制 damp 值覆盖（快速消散水波高度场）
    if (s_softResetActive) {
        if (now >= s_softResetDeadline) {
            s_softResetActive = false;
        } else {
            damp = s_softResetDamp;
        }
    }
    if (frameDt > 0.25) frameDt = 0.25;

    // 鼠标位置已由 mousesample 统一固定频率平滑(帧率无关,以水波为基准),
    // mu/mv 直接可用, 不在此内部重复平滑/跳变检测。
    float smU = mu, smV = mv;
    if (!onImage) {
        s_dropU = s_dropV = -1.0f;
        s_prevX = s_prevY = -1.0f;
    }

    // 待处理落点 (声浪/雨丝/冰雹): 只处理 triggerTime<=now 的落点
    // 未到时的保留 (声浪冲击按风向延迟: 入口→出口 0~360ms)
    if (!s_pendingDrops.empty()) {
        int n = (int)s_pendingDrops.size();
        for (int i = 0; i < n; i++) {
            auto& d = s_pendingDrops[i];
            if (d.triggerTime > now) continue; // 还没到触发时刻
            // maskSlot=-1: 精确位置注入 (声场模式), 跳过mask复核
            if (d.maskSlot >= 0) {
                auto slot = (fxcurvemask::Slot)d.maskSlot;
                if (fxcurvemask::active(slot) &&
                    !fxcurvemask::containsUV(slot, d.u, d.v)) {
                    // #2429续2: mask 外落点标记已处理 (否则永久滞留队列,
                    // 每执行帧空转复查 + 队列永非空干扰闲置判定)
                    d.triggerTime = -1.0;
                    s_stMaskDrop++;   // #2527统计
                    continue;
                }
            }
            dropAtImageUV(d.u, d.v, xf.dw, xf.dh, d.radiusPx, d.strength,
                          d.sound ? "snd" : "bass", d.skipPerspFade);
            d.triggerTime = -1.0; // 标记已处理
        }
        // 移除已处理的落点
        s_pendingDrops.erase(
            std::remove_if(s_pendingDrops.begin(), s_pendingDrops.end(),
                           [](const PendingDrop& d) { return d.triggerTime < 0.0; }),
            s_pendingDrops.end());
    }

    // 鼠标交互: 点击边沿另加一次脉冲; 悬停与按住拖动都沿轨迹注入连续线段
    // (木棍插入水面后滑动 = 点到线段 SDF, 不是一串离散点脉冲)。
    // #9656十一轮: 点击改锁存消费 — 当帧边沿或锁存(节流间隙快点击),
    // 落点用点击时刻坐标独立判定(不依赖onImage), "大概率无效"根治
    bool clickEdge = (onImage && buttonDown && !s_prevDown);
    float clickX = mouseX, clickY = mouseY;
    if (!clickEdge && s_clickLatch) {
        clickEdge = true;
        clickX = s_latchX;
        clickY = s_latchY;
    }
    s_clickLatch = false;
    if (clickEdge && allowNewDrops) {
        float cu, cv;
        if (screenToImageUV(xf, clickX, clickY, cu, cv)) {
            // #9656十一轮: 半径与移动交互统一(0.75→2.0) — 波幅波长一致
            dropAtImageUV(cu, cv, xf.dw, xf.dh, radiusPx * 2.0f, clickStr, "click", false);
            s_dropU = cu;
            s_dropV = cv;
        }
    }
    if (onImage && allowNewDrops) {
        // 轨迹: 插入水中的棍子划出连续线状 — 上基准点→当前点整段触发
        // (点到线段 SDF 一次覆盖整段; 按下拖动与悬停同一条链)
        if (s_dropU < 0.0f) {
            dropAtImageUV(smU, smV, xf.dw, xf.dh, radiusPx * 2.0f, moveStr, "move", false);
            s_dropU = smU;
            s_dropV = smV;
        } else {
            float du = smU - s_dropU;
            float dv = smV - s_dropV;
            float dist = std::sqrt(du * du + dv * dv);
            // 小位移 (<0.75 texel) 不发 pass — 静止悬停时不空转 GPU;
            // 位移一超过阈值立即触发线段, 慢速/快速移动都连续无缝
            if (dist >= kMoveSegMinUV) {
                // 跨屏瞬移不拖长线, 从新点起手; 半屏内的快划仍是整段
                bool jump = dist > 0.45f;
                if (jump)
                    dropAtImageUV(smU, smV, xf.dw, xf.dh, radiusPx * 2.0f, moveStr, "move", false);
                else
                    dropSegAtImageUV(s_dropU, s_dropV, smU, smV, xf.dw, xf.dh,
                                     radiusPx * 2.0f, moveStr, "move", false);
                s_dropU = smU;
                s_dropV = smV;
            }
        }
        s_prevX = smU;
        s_prevY = smV;
    } else if (onImage) {
        s_prevX = smU;
        s_prevY = smV;
    }
    s_prevDown = buttonDown;

    // #2988 (风主令 msg#15198): 非海洋 2D 水波仿真域 = 水面优先/地面 mask。
    // mask外高度场恒零 + 岸内宽带渐隐吸收 (ps_update) — 波能量不再越过岸线
    // 到陆地/天空区并在图片边界反射回流成幻影波; 渲染层另有硬门控
    // (ps_render #2988)。吸收带宽按 mask 分辨率换算 mip (与 ps_render #10112
    // 融合带同族语义), 具体标定见下方 0.4% 图片宽注释。
    // 海洋模式禁用: HF 供 ps_ocean interactionRipple 采样, WRAP环面语义不变。
    SimMask simMask;
    if (!weather::params().oceanEnabled) {
        const fxcurvemask::Slot mslot =
            fxcurvemask::active(fxcurvemask::Slot::Ripple)
                ? fxcurvemask::Slot::Ripple
                : fxcurvemask::Slot::Ground;
        const int mw = fxcurvemask::resolution(mslot);
        if (fxcurvemask::active(mslot) && mw >= 8)
            simMask.srv = fxcurvemask::srv(mslot);
        if (simMask.srv) {
            simMask.aspect = xf.dw / (std::max)(xf.dh, 1e-4f);
            // 吸收带宽 = 0.4% 图片宽 (mip按mask分辨率换算 → 尺度不变)。
            // 不宜更宽: mask是实心多边形, 模糊覆盖窄于带宽时整条水域都被
            // 逐步衰减 (细河/窄湖水波被抹平), 0.4% (res1024≈4texel≈8px)
            // 已覆盖波前数步 → 吸收非反射, 且宽水域内 cov=1 零影响。
            simMask.mip = log2f((std::max)(0.004f * (float)mw, 1.0f));
        }
    }

    // (#2514) GPU段计时: 2D水波模拟段 (drop批flush + updateSim 子步循环)
    static bool s_rplSimReg = (gpuDbgRegister(kGpuDbgRplSim, "rplSim"), true);
    (void)s_rplSimReg;
    {
    GPU_DBG_SCOPE(kGpuDbgRplSim);
    // (#2514) 解析仿真门 (与 updateSim 解析分支同门): 解析场=池参数的纯函数,
    // 无传播步进 — 批注入的 GPU 写入会被解析分支 clear 覆盖 (纯浪费), 且
    // 子步循环每子步重画同一解析场 (幂等但倍数浪费) → 跳过批 flush 与子步
    const bool analyticSim = kRingAnalyticEnable && batchDropGate() && s_psRingAnalytic;
    // #2514 执行帧批注入 flush (单 draw 汇总本帧全部落点) — 置于第一次
    // updateSim 之前, 保持「注入→传播」顺序 = 原逐注入 draw+swap 语义
    if (!analyticSim) flushBatchDrops(xf);

    s_simAccum += frameDt;
    // #2209 水流平流: 涟漪场随水流输运 (方向语义同海洋 flowOff;
    // 输运速度=flowSpeed 纯值 — 与 FFT flowOff/浮叶漂移三方同速,
    // 不乘 waveSpeed(波速滑条只缩放波传播, 不缩放水体输运))
    // 世界 m/s → 图片 UV/s: 取景宽恒 200m → 高 200/asp m
    // (asp=dw/dh), v 向下而 +Z 深处对应图像向上 → v 分量取负 → HF
    // 各向异性域 (imageUVToHf 导数同式: 竖图u·asp / 横图v/asp)
    float advPerSec[2] = {0.0f, 0.0f};
    {
        const weather::Params& fp = weather::params();
        if (fp.flowSpeed > 0.001f) {
            float fd = fp.flowDir * 3.14159265f / 180.0f;
            float fx = sinf(fd) * fp.flowSpeed;
            float fz = cosf(fd) * fp.flowSpeed;
            float asp = (std::max)(xf.dw, 1e-4f) / (std::max)(xf.dh, 1e-4f);
            float duImg = fx / 200.0f;               // 图片u UV/s
            float dvImg = -fz * asp / 200.0f;        // 图片v UV/s (高=200/asp m)
            advPerSec[0] = (asp < 1.0f) ? duImg * asp : duImg;
            advPerSec[1] = (asp < 1.0f) ? dvImg : dvImg / asp;
        }
        // [DEBUG-2209] 平流值实证日志 (2s节流; --debug/--log 调试构建可见)
        static double s_advDbgT = 0.0;
        double nowDbg = platformGetTime();
        if (logDebugEnabled() && nowDbg - s_advDbgT > 2.0) {
            s_advDbgT = nowDbg;
            dbgPrint("[ripples#2209] adv: flow=%.2f dir=%.0f adv/s=(%.5f,%.5f)\n",
                     fp.flowSpeed, fp.flowDir,
                     advPerSec[0], advPerSec[1]);
        }
    }
    int steps = 0;
    const int kMaxSteps = 3;
    // #2429 低特效: 仿真区 = 活跃波圆 union (psUpdate scissor, 免全水面计算);
    // 无活跃波 → 跳过 GPU pass (池空=最老波已 >kLowVisSteps 步, 场低于可见
    // 阈值); 非低特效 = 全幅原语义
    D3D11_RECT lowUpdR = {};
    const D3D11_RECT* lowUpdP = nullptr;
    bool lowSimSkip = false;
    if (s_lowMode) {
        // 入档宽限: 高档期注入的遗留波不在池内 (union 不含 = 会冻结在可见
        // 幅值) — 宽限期内恒全幅 update, 遗留波沿同一 hd 曲线自然衰减到
        // 不可见后才切区域化。(#2532) 双条件收口: 墙钟 3s 且 仿真步
        // ≥kLowVisSteps — 慢机(WARP)3s 墙钟内步数不足时遗留波仍可见,
        // 只按墙钟收口会冻结可见残场 (与波池墙钟逐出同根)
        const bool inGrace =
            s_lowEnterT > 0.0 &&
            ((now - s_lowEnterT) < kLowPoolWindow ||
             (s_simSteps - s_lowEnterStep) < kLowVisSteps);
        if (inGrace) {
            lowUpdP = nullptr;
        } else if (lowWaveUnion(&lowUpdR)) {
            lowUpdP = &lowUpdR;
        } else {
            lowSimSkip = true;
        }
    } else if (!weather::params().oceanEnabled) {
        // #3103 高特效仿真域 union scissor (2D交互波路径, 海洋模式不动):
        // 活跃波圆(HF UV中心+σ+波速扩展+stencil余量)bbox → updateSim只仿真bbox内,
        // bbox外场恒平(无波=本来无效果)=质量无损, bbox内全分辨率保真+波速不变。
        // 全空→跳过仿真(闲置旁路)。波衰减到不可见后忽略(evict按heightDamp幅值<0.02)。
        float hd = dampToHeightDamp(damp);
        long long evictSteps = (hd >= 1.0f) ? (long long)4e9 :
            (long long)(logf(0.02f) / logf(hd));   // hd^n<0.02 → 不可见
        if (evictSteps < 64) evictSteps = 64;       // 下限防过早冻结可见残波
        const float margin = 4.0f + 3.0f * ceilf(s_waveSpeed);   // stencil邻域+本执行帧传播余量(同低特效)
        int minX = s_res, minY = s_res, maxX = 0, maxY = 0;
        bool anyActive = false;
        for (int i = 0; i < 256; i++) {
            if (s_scWaves[i].r0 <= 0.0f) continue;   // 空槽
            long long ageSt = s_simSteps - s_scWaves[i].step0;
            if (ageSt < 0 || ageSt > evictSteps) continue;   // 已衰减不可见
            float rOut = s_scWaves[i].r0 + s_waveSpeed * (float)ageSt + margin;
            float cx = s_scWaves[i].hu * (float)s_res;
            float cy = s_scWaves[i].hv * (float)s_res;
            if (cx - rOut < 0.0f || cx + rOut > (float)s_res ||
                cy - rOut < 0.0f || cy + rOut > (float)s_res) {
                minX = 0; minY = 0; maxX = s_res; maxY = s_res;   // 越界波→保守全屏防漏
                anyActive = true;
                break;
            }
            int x0 = (int)(cx - rOut), x1 = (int)(cx + rOut) + 1;
            int y0 = (int)(cy - rOut), y1 = (int)(cy + rOut) + 1;
            if (x0 < minX) minX = x0;
            if (x1 > maxX) maxX = x1;
            if (y0 < minY) minY = y0;
            if (y1 > maxY) maxY = y1;
            anyActive = true;
        }
        if (!anyActive) {
            lowSimSkip = true;   // 无活跃波 → 跳过仿真(场恒平=无效果, 质量无损)
        } else {
            lowUpdR.left = minX; lowUpdR.top = minY;
            lowUpdR.right = maxX; lowUpdR.bottom = maxY;
            lowUpdP = &lowUpdR;
        }
    } else {
        // #3375 海洋模式闲置旁路: 海洋真渲染时2D水波渲染已抑制(setRenderSuppressed),
        // 仿真仍每帧全幅updateSim(res≤1024)。全空闲无波源时场经heightDamp已衰减至
        // 不可见, 步进平场纯浪费 → 跳过。条件=无待处理落点+无click锁存+s_scWaves无
        // 活跃波(evictSteps同#3103)+evictSteps步内无GPU粒子触水事件(GPU落点不登记
        // s_scWaves, 以s_evtLastStep步龄追踪, 防粒子消失后残波冻结)。鼠标/点击注入
        // 当场登记s_scWaves→anyActive自动唤醒。海洋不做scissor区域化(WRAP语义保留)。
        static bool s_oceanIdleSkip = false;   // 闲置旁路状态: 转换诊断(#3375, --debug可见)
        bool oceanSkip = false;
        if (s_pendingDrops.empty() && !s_clickLatch) {
            float hd = dampToHeightDamp(damp);
            long long evictSteps = (hd >= 1.0f) ? (long long)4e9 :
                (long long)(logf(0.02f) / logf(hd));
            if (evictSteps < 64) evictSteps = 64;
            bool anyActive = false;
            for (int i = 0; i < 256; i++) {
                if (s_scWaves[i].r0 <= 0.0f) continue;   // 空槽
                long long ageSt = s_simSteps - s_scWaves[i].step0;
                if (ageSt < 0 || ageSt > evictSteps) continue;   // 已衰减不可见
                anyActive = true;
                break;
            }
            bool evtFresh = (s_simSteps - s_evtLastStep) <= evictSteps;
            oceanSkip = !anyActive && !evtFresh && !particleWavesActive();
        }
        if (oceanSkip) {
            lowSimSkip = true;   // 场平+无GPU事件 → 跳过仿真(质量无损)
            if (!s_oceanIdleSkip) {
                dbgPrint("[ripples#3375] 海洋闲置旁路: 无活跃波+无GPU触水事件, 跳过仿真 res=%d\n", s_res);
                s_oceanIdleSkip = true;
            }
        } else if (s_oceanIdleSkip) {
            dbgPrint("[ripples#3375] 海洋唤醒: 波源活跃, 恢复仿真\n");
            s_oceanIdleSkip = false;
        }
    }
    // waveSpeed=vfxF*2.5 (UI 0~2 → 0~5)
    // 子步上限: 每子步是整张 RTV pass; res≤1024 档 4→12 (#9745十四轮b:
    // 海洋模式 HF 封顶 1024 后波速对齐典型需 ~5.4 子步, 极端参数封顶 12;
    // 12×1024²×16B×60fps ≈ 12GB/s, 可接受), 常见档(≤1.6)完全不受影响。
    // 1:1 像素对齐档(res>1024)保持 8: 非海洋滑条语义不变 (R16G16F 每子步
    // 整张 RTV pass, 8×3=24 pass/帧, 纹理带宽 8B/texel(#3322 自 RG32F 再减半))。
    const int kMaxSubSteps = s_res > 1024 ? 8 : 12;
    if (!lowSimSkip) {
    if (analyticSim) {
        // (#2514) 解析场 = 池参数的纯函数 (波形查表合成, 无传播步进):
        // 每执行帧画一次即可, 子步循环只会重复重画同一内容 (幂等但倍数
        // 浪费); 时间由解析钟(age/墙钟)管理, 清空累加器
        updateSim(damp, -1.0f, nullptr, &simMask);
        s_simAccum = 0.0;
    } else {
    while (s_simAccum >= kSimDt && steps < kMaxSteps) {
        if (s_waveSpeed <= 1.0f) {
            // waveSpeed ≤ 1: delta < 1 texel, CFL 安全, 直接步进
            updateSim(damp, -1.0f, lowUpdP, &simMask);
        } else {
            // waveSpeed > 1: delta 已钳为 1 texel (CFL 安全), 用子步加速
            // 分数累加器保证非整数 waveSpeed (如 1.5) 时间平均精确
            s_subStepFrac += s_waveSpeed;
            int subSteps = (int)s_subStepFrac;
            s_subStepFrac -= (float)subSteps;
            if (subSteps < 1) subSteps = 1;
            if (subSteps > kMaxSubSteps) subSteps = kMaxSubSteps;
            // 阻尼补偿: subDamp^n = damp → 每个 base step 总阻尼不变
            float subDamp = std::pow(damp, 1.0f / (float)subSteps);
            // 高度耗散同样按子步数补偿 (subHd^n = hd)
            float subHd = std::pow(dampToHeightDamp(damp), 1.0f / (float)subSteps);
            for (int i = 0; i < subSteps; i++)
                updateSim(subDamp, subHd, lowUpdP, &simMask);
            s_lastSubSteps = subSteps;
        }
        // #10288 平流=采样域偏移: 累计偏移随模拟钟推进 (HF UV, [0,1)回卷);
        // 消费端(ps_ocean/vs_grid/ps_render)以 -s_advAccum 采样, 注入端
        // 以 +s_advAccum 回写 — 高度场内容永不重采样 = 零扩散刚体平移
        if (s_worldOn) {
            const weather::Params& fpw = weather::params();
            if (fpw.flowSpeed > 0.001f) {
                float fd = fpw.flowDir * 3.14159265f / 180.0f;
                s_worldAdv[0] += sinf(fd) * fpw.flowSpeed * (float)kSimDt;
                s_worldAdv[1] += cosf(fd) * fpw.flowSpeed * (float)kSimDt;
            }
        } else {
            s_advAccum[0] += advPerSec[0] * (float)kSimDt;
            s_advAccum[1] += advPerSec[1] * (float)kSimDt;
            s_advAccum[0] -= floorf(s_advAccum[0]);
            s_advAccum[1] -= floorf(s_advAccum[1]);
        }
        s_simAccum -= kSimDt;
        steps++;
        s_simSteps++;   // (#2532) 波池/union 记账钟: 1 基础步 = 波前 ws texel + 全场 hd 一次
    }
    if (steps >= kMaxSteps) s_simAccum = 0.0;
    }
    }
    if (s_worldOn) rebaseWorldAdv();
    }  // (#2514) rplSim scope

    // 海洋水体模式: 渲染抑制 — 只仿真(落点/传播), 水面像素由 dx11ocean
    // 接管渲染; 场景捕获/扭曲pass/跳帧缓存全部停用 (RT 保持 image+sky 原样)。
    if (!s_renderSuppressed) {
        // (#2514) GPU段计时: 2D水波渲染段 (applyRender 扭曲 + captureDisp 缓存)
        static bool s_rplRendReg = (gpuDbgRegister(kGpuDbgRplRend, "rplRend"), true);
        (void)s_rplRendReg;
        GPU_DBG_SCOPE(kGpuDbgRplRend);
        if (analyticRender) {
            // (#2514 风主令#11787) 细圈渲染生产端: 池快照→细圈批 + 屏幕 bbox
            // (含折射采样 halo); 场景捕获延迟至此按细圈区域化 (帧头已跳过)。
            // 池空 = 全域平坦 = RT 本帧干净场景即正确输出, 三 pass 全跳;
            // s_lastRingValid=false → 跳帧 blit 亦跳过 (无残留铺回)。
            CBWaveBatch wb = {};
            const int n = lowRingFill(wb);
            int ringBox[4];
            const float pert = p.perturbance >= 0.0f ? p.perturbance : 0.03f;
            if (n > 0 && lowRingScreenBox(ringBox, wb, n, xf, pert)) {
                s_anBatch = wb;
                s_anN = n;
                for (int i = 0; i < 4; i++) s_lastRingBox[i] = ringBox[i];
                s_lastRingValid = true;
                if (captureScene(ringBox)) {
                    applyRender(pert, p.perspective, xf, p, scPtr);
                    captureDisp(ringBox);
                } else {
                    // 捕获失败: 本帧不渲染不缓存 — 清 valid 防跳帧 blit 铺回
                    // 陈旧 disp 覆盖本帧干净场景 (下执行帧重试)
                    s_anN = 0;
                    s_lastRingValid = false;
                }
            } else {
                s_anN = 0;
                s_lastRingValid = false;
            }
        } else {
            applyRender(p.perturbance >= 0.0f ? p.perturbance : 0.03f, p.perspective,
                        xf, p, scPtr);

            // 执行帧尾部抓取扭曲后画面 → 缓存 (跳帧时 blitDispFrame 铺回,
            // 消除扭曲/干净交替闪烁)。时点=applyRender 后、粒子 overlay 前, 画面干净。
            captureDisp(capBox);
        }
    }
    ID3D11RenderTargetView* rtv = g_dx11.rtv;
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
}

void injectRandomDrops(int count, float radiusPx, float strength,
                       fxcurvemask::Slot maskSlot, bool avoidObstacle) {
    injectRandomDropsUV(count, radiusPx, strength, maskSlot, avoidObstacle,
                        nullptr, nullptr, 0);
}

int injectRandomDropsUV(int count, float radiusPx, float strength,
                        fxcurvemask::Slot maskSlot, bool avoidObstacle,
                        float* outU, float* outV, int outCap) {
    if (count <= 0) return 0;
    if (!g_dx11.device || g_dx11.width < 2 || g_dx11.height < 2) return 0;
    if (radiusPx < 0.05f) radiusPx = 0.05f;
    if (strength < 0.0f) strength = 0.0f;
    if (strength < 1e-6f) return 0; // 涟漪强度≈0: 不排队

    const bool maskOn = fxcurvemask::active(maskSlot);
    const bool obstOn = avoidObstacle && fxcurvemask::active(fxcurvemask::Slot::Obstacle);
    s_pendingDrops.reserve(s_pendingDrops.size() + (size_t)count);
    // 海洋模式环境注入跳稀 (#9642: 雨滴 40/s 全域×半径2 = 涟漪环全域重叠
    // 干涉细胞纹; 保留40% → 环距>环径, 确定性奇偶跳无随机开销)。
    // #9656十四轮b: 从 dropSegAtImageUV(所有注入共用路径, click/move 被
    // 误伤60%) 移到此处入队时 — 只稀疏雨/雹/微风等环境量注入
    static unsigned s_oceanSkip = 0;
    int queued = 0;
    for (int i = 0; i < count; i++) {
        float u = 0.5f, v = 0.5f;
        bool ok = false;
        // 无mask回落: 水面大概率位于图片底部带 (同雨冠花 pickCrownUVs
        // 回落逻辑) — 全图随机大半落在天空/陆地, 波不可见 (#2527 w3实测)
        const float vb = maskOn ? 0.0f : 0.85f;
        const float vr = maskOn ? 1.0f : 0.135f;
        for (int attempt = 0; attempt < ((maskOn || obstOn) ? 64 : 1); attempt++) {
            u = (float)(rand() % 10000) / 9999.0f;
            v = vb + vr * (float)(rand() % 10000) / 9999.0f;
            if (maskOn && !fxcurvemask::containsUV(maskSlot, u, v)) continue;
            if (obstOn && fxcurvemask::containsUV(fxcurvemask::Slot::Obstacle, u, v)) continue;
            ok = true;
            break;
        }
        if (!ok) continue;
        if (weather::params().oceanEnabled && !s_lowMode) {
            s_oceanSkip++;
            if (s_oceanSkip % 5u < 3u) continue;   // 保留 40% 落点
        }
        s_pendingDrops.push_back({u, v, radiusPx, strength, (int)maskSlot, 0.0});
        s_stInjQ++; s_stWinInjQ++;   // #2527统计
        if (outU && outV && queued < outCap) {
            outU[queued] = u;
            outV[queued] = v;
        }
        queued++;
    }
    return queued;
}

void injectDropAt(float u, float v, float radiusPx, float strength,
                  bool skipPerspFade, bool sound) {
    if (!g_dx11.device || g_dx11.width < 2 || g_dx11.height < 2) return;
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return;
    if (radiusPx < 0.05f) radiusPx = 0.05f;
    if (strength < 0.0f) strength = 0.0f;
    if (strength < 1e-6f) return;
    // maskSlot=-1 表示不做mask复核 (精确位置注入)
    // skipPerspFade=true: 声场模式跳过透视高度衰减, 中高频力度不被削弱
    // sound=true (#2514): 声场事件标记 — 准入走环境统一16Hz令牌 (风主令)
    // #2530: 轻物触水事件传 (false, false) → 透视衰减+环境波("bass")准入
    s_pendingDrops.push_back(
        {u, v, radiusPx, strength, -1, 0.0, skipPerspFade, sound});
}

void getAdvUV(float out[2]) {   // #10288 涟漪HF累计平流偏移 (ocean CB r24.zw)
    if (!out) return;
    out[0] = s_advAccum[0];
    out[1] = s_advAccum[1];
}

bool worldSpaceActive() { return s_worldOn && s_boxSize >= 1.0f; }

bool particleWavesActive() {
    return s_renderSuppressed && (s_evtPending || s_simSteps - s_evtLastStep <= 180);
}

void getWorldBox(float centerXZ[2], float sizeXZ[2]) {
    if (centerXZ) { centerXZ[0] = s_boxC[0]; centerXZ[1] = s_boxC[1]; }
    if (sizeXZ) { sizeXZ[0] = s_boxSize; sizeXZ[1] = s_boxSize; }
}

void getWorldAdv(float out[2]) {
    if (!out) return;
    out[0] = s_worldAdv[0];
    out[1] = s_worldAdv[1];
}

void injectDelayedDrops(int count, float radiusPx, float strength,
                        float windDirU, float windDirV, float maxDelaySec,
                        fxcurvemask::Slot maskSlot) {
    if (count <= 0) return;
    if (!g_dx11.device || g_dx11.width < 2 || g_dx11.height < 2) return;
    if (radiusPx < 0.05f) radiusPx = 0.05f;
    if (strength < 0.0f) strength = 0.0f;
    if (strength < 1e-6f) return;

    const bool maskOn = fxcurvemask::active(maskSlot);
    // 风向投影范围: u,v ∈ [0,1]
    // proj = u*windDirU + v*windDirV, 范围 [min, max]
    // 归一化: 投影最小(风入口) → delay=0, 投影最大(风出口) → delay=maxDelaySec
    float projMin = (windDirU < 0.0f ? windDirU : 0.0f) + (windDirV < 0.0f ? windDirV : 0.0f);
    float projMax = (windDirU > 0.0f ? windDirU : 0.0f) + (windDirV > 0.0f ? windDirV : 0.0f);
    float projRange = projMax - projMin;
    if (projRange < 1e-4f) projRange = 1.0f; // 无方向时不延迟

    double now = platformGetTime();
    s_pendingDrops.reserve(s_pendingDrops.size() + (size_t)count);
    for (int i = 0; i < count; i++) {
        float u = 0.5f, v = 0.5f;
        bool ok = false;
        for (int attempt = 0; attempt < (maskOn ? 64 : 1); attempt++) {
            u = (float)(rand() % 10000) / 9999.0f;
            v = (float)(rand() % 10000) / 9999.0f;
            if (maskOn && !fxcurvemask::containsUV(maskSlot, u, v)) continue;
            ok = true;
            break;
        }
        if (!ok) continue;
        // 按落点在风向上的投影计算延迟: 入口→出口 线性映射
        float proj = u * windDirU + v * windDirV;
        // 归一化到 [0,1]
        float delayFrac = (proj - projMin) / projRange;
        if (delayFrac < 0.0f) delayFrac = 0.0f;
        if (delayFrac > 1.0f) delayFrac = 1.0f;
        double delay = delayFrac * maxDelaySec;
        s_pendingDrops.push_back({u, v, radiusPx, strength, (int)maskSlot, now + delay});
    }
}

void requestSoftReset(float durationSec, float decayVfxD) {
    if (durationSec <= 0.0f) return;
    // vfxD → damp 映射（与 main_dx11.cpp frame() 中一致）
    float x = decayVfxD;
    if (x < 0.0f) x = 0.0f;
    if (x > 1.5f) x = 1.5f;
    float damp;
    if (x <= 0.60f) {
        float t = x / 0.60f;
        damp = 1.0f + (0.995f - 1.0f) * t;
    } else {
        float t = (x - 0.60f) / (1.5f - 0.60f);
        damp = 0.995f + (0.92f - 0.995f) * t;
    }
    if (damp < 0.90f) damp = 0.90f;
    if (damp > 1.0f) damp = 1.0f;

    double now = platformGetTime();
    s_softResetActive = true;
    s_softResetDeadline = now + (double)durationSec;
    s_softResetDamp = damp;
    dbgPrint("[ripples] softReset: duration=%.3fs decayVfxD=%.2f damp=%.4f deadline=%.3f\n",
             durationSec, decayVfxD, damp, s_softResetDeadline);
}

void clearHeightField() {
    s_evtLastStep = -1000000000LL;
    s_evtPending = false;
    if (!g_dx11.context) return;
    // 清零双高度场 RTV (ping-pong 两块都要清, 否则读/写块残留)
    float clear[4] = {0, 0, 0, 0};
    for (int i = 0; i < 2; i++) {
        if (s_heightRtv[i]) g_dx11.context->ClearRenderTargetView(s_heightRtv[i], clear);
    }
    // 清零待处理落点 + 清空批处理登记 (已整体清零, 无需再走衰减; #2514 批内
    // 未 flush 落点随清零作废 — 与 pendingDrops.clear 同语义)
    s_pendingDrops.clear();
    s_batchDropN = 0;
    s_softResetActive = false;
    s_dispValid = false;   // 波场已清零, 缓存扭曲画面随之失效
    // #2429续2: 波池同步清空 (场已清零, 池内波已不存在; 否则空池占用期
    // 新波被拒 + idleFor 虚增 → 间歇性无波)
    s_lowPoolHead = s_lowPoolN = 0;
    s_lowHadInject = false;
}

ID3D11ShaderResourceView* heightFieldSrv() {
    return (s_heightTex[0] && s_res > 0) ? s_heightSrv[s_read] : nullptr;
}

int heightFieldRes() {
    return s_res;
}

void setRenderSuppressed(bool suppressed) {
    if (s_renderSuppressed == suppressed) return;
    s_renderSuppressed = suppressed;
    if (suppressed)
        s_dispValid = false;   // 抑制期间不维护跳帧缓存
}

bool renderSuppressed() {
    return s_renderSuppressed;
}

RippleStats getRippleStats() {   // #2527 永久诊断 (/rpc/ripples/stats)
    RippleStats st = {};
    st.tryTotal = s_stTry;
    st.passTotal = s_stPass;
    st.envFullTotal = s_stEnvFull;
    st.poolFullTotal = s_stPoolFull;
    st.oceanRejTotal = s_stOceanRej;
    st.injQTotal = s_stInjQ;
    st.maskDropTotal = s_stMaskDrop;
    const double now = platformGetTime();
    st.windowSec = (std::max)(0.001, now - s_stWinT);
    st.tryPerSec = (float)((double)s_stWinTry / st.windowSec);
    st.passPerSec = (float)((double)s_stWinPass / st.windowSec);
    st.injQPerSec = (float)((double)s_stWinInjQ / st.windowSec);
    s_stWinT = now;
    s_stWinTry = s_stWinPass = s_stWinInjQ = 0;
    int envN = 0, interN = 0;
    for (int i = 0; i < s_lowPoolN; i++) {
        if (s_lowPool[(s_lowPoolHead + i) % 64].interact) interN++;
        else envN++;
    }
    st.poolN = s_lowPoolN;
    st.envN = envN;
    st.interactN = interN;
    st.pendN = (int)s_pendingDrops.size();
    st.lowMode = s_lowMode ? 1 : 0;
    st.res = s_res;
    st.renderSuppressed = s_renderSuppressed ? 1 : 0;
    return st;
}

int envPoolCount() {
    // (#2532) 非交互波(环境+声场)池占用 — VM环境波直供的并发门用;
    // 与 getRippleStats().pool.envN 同源但不复位窗口计数(可每帧调用)
    int n = 0;
    for (int i = 0; i < s_lowPoolN; i++) {
        if (!s_lowPool[(s_lowPoolHead + i) % 64].interact) n++;
    }
    return n;
}

void shutdown() {
    destroyHeight();
    destroyScene();
    destroyWindTex();   // #2419 风微波烘焙纹理
    releaseShaders();
    s_shaderGen = -1;
    s_prevX = s_prevY = -1;
    s_prevDown = false;
    s_dropU = s_dropV = -1;
    s_pendingDrops.clear();
    s_simAccum = 0.0;
    s_simLastTime = 0.0;
    s_subStepFrac = 0.0f;
    s_dropDiagLeft = 0;   // #2316: 诊断回读默认关 (#10899)
    s_softResetActive = false;
    s_renderSuppressed = false;
    // 低特效状态复位
    s_lowMode = false;
    s_lowEnterT = -1.0;
    s_lowLastInjectT = 0.0;
    s_lowLastMoveT = 0.0;
    s_lowPoolHead = s_lowPoolN = 0;
    s_lowIdle = false;
    s_lowHadInject = false;
    s_batchDropN = 0;   // #2514 批注入登记随停机/清场作废 (CPU 镜像免清)
    s_windBakeLastT = -1.0;   // #2419 烘焙节流钟复位
    // 风生微波状态复位
    windstate::reset(s_wind);
    s_turbPhase = 0.0f;
}

} // namespace dx11ripples

