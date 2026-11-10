#pragma once
// ============================================================================
// dx11_sky.h — 动态天空/体积云 DX11 后处理 pass
//
// 在 image+softbody 画完后、水波之前执行:
//   pass A (低分辨率): 体积云 raymarch → cloudRT (RGBA16F: L + alpha)
//   pass B (全分辨率): 大气/日月/星空/云合成 → 天空线框 mask 内替换写回 RT
// 与海洋/水波共享天气状态 (weather::params/state)。
// ============================================================================
#ifdef FCC_USE_DX11

#include <d3dcommon.h>  // ID3DBlob (SDK 里是 ID3D10Blob 的 typedef, 不可前向声明)

struct ID3D11VertexShader;
struct ID3D11PixelShader;
struct ID3D11ShaderResourceView;

namespace dx11sky {

// #2663 轨迹交互场 (海洋云影同步消费; null=未就绪)
ID3D11ShaderResourceView* cloudTrailSrv();
// #2663 轨迹交互对云 march 生效标志 (含关闭后排空窗)
float cloudTrailOn();
// #2663 3D轨迹注入 (任意线程安全): 世界空间轨迹点写入云轨迹场 — 与鼠标
// 轨迹同一原理, 供 3D 粒子 (如飞行器) 飞过云层生成喷气航迹云带 /
// 驱散条带空洞 (#12551; #12559: 泛 3D 轨迹支持, 非鸟类专属)。
//   radiusM = 种子线半径 (米; 细线 ~60m≈1.5texel@2048²场) **且** =带半径目标 —
//     场以 radiusM/τgen texel/秒 膨胀渐宽, 稳态剖面 amp(d)=A·exp(-d/radiusM)
//     (#2663八轮: 带体从细线渐渐生长, 非瞬间块);
//   strength = 带符号沉积量 (正=云带生成 / 负=空洞驱散; "喷涂 per 距离"尺度 ≈
//     |目标幅|·间距/(2·radiusM), 参照 dx11_sky.cpp 鼠标路径) — 场端按滑条|v|
//     钳幅 (滑条激活时), 滑条关仅3D注入时上限=1。
//   每帧调用; 场内经风平流/渐进生长/双τ衰减统一演化; ring 16 满丢弃。
void trailSplatInject(float wx, float wz, float radiusM, float strength);

// #2663八轮 轨迹场实时诊断 (updateCloudTrail 每帧写; debug-server sky域读)
struct TrailDiag {
    bool on = false;        // 场更新/march 生效 (含关闭后排空窗)
    bool brushWant = false; // 滑条|v|>0.001 且天空开
    bool injPending = false; // 3D注入 ring 有待排水项
    int stamps = 0;         // 本帧种子点数 (鼠标段+注入)
    float brush = 0.0f;     // 滑条值
    float cap = 0.0f;       // 幅上限 = |滑条| (注入独立激活时=1)
    float growL = 0.0f;     // 带半径目标 (世界 m)
    float growPx = 0.0f;    // 同一目标的屏幕 px 半径
    float spreadTexel = 0.0f;   // 本帧膨胀 texel (=growL/80m/τgen·dt)
    int dbgMode = 0;        // FCC_SKY_TRAIL_DEBUG (1=合成光标轨迹 2=3D注入mover)
    double lastT = 0.0;     // 最近一次场更新时刻 (platformGetTime)
};
TrailDiag cloudTrailDiag();

// #2663八轮 轨迹场 GPU 回读诊断 (须主线程调用): R/G max/mean; pathOut 非空
// → PGM(P5) 灰度落盘目检 (channel 0=R 生成带 / 1=G 驱散空洞)。调试专用。
bool cloudTrailDump(const char* pathOut, int channel, float& rMax, float& gMax,
                    float& rMean, float& gMean, int& res);

// #2663六轮 云轨迹交互显示 (#12567×3): ImGui 前景层画消费侧种子线轨迹
// (青线2s渐隐+白点) 与最新stamp半径 (黄圈, 云带应从黄圈处平滑渐宽),
// 与生成的云带同源同屏验证。每帧前景绘制点调用; env weather.cloudTrailDebug。
void drawTrailDebugOverlay();

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138 主线程帧路径永不做
// D3DCompile; 编译/报错期间旧 shader 继续渲染 = 画面与UI不卡) ----
// (#2349) blob 模式(同 ocean #2180): bg 纯 D3DCompile 产 blob, 零设备
// Create* 调用(#2217/#2228铁律 — 旧 bg Create* 与主线程 Present 并发
// 在 NVIDIA 驱动有崩溃路径); Create* 归主线程 adoptShaders。
struct ShaderBuild {
    ID3DBlob* vs = nullptr;
    ID3DBlob* psClouds = nullptr;
    ID3DBlob* psSky = nullptr;
    ID3DBlob* psLight = nullptr;  // (#2341) 全屏场景光照PS(ps_light.hlsl,
                                   // 可选: 失败保留旧, frame判空跳过=昼间语义)
    ID3DBlob* psMean = nullptr;   // #2228 场景均值PS(内联源,可选:
                                   // 失败保留旧, computeSceneMean跳过)
    ID3DBlob* psMeanAvg = nullptr;  // (#2316) 16×16→1×1均值GPU归约PS
                                     // (ps_mean_avg.hlsl, 可选: 失败回退CB默认)
    ID3DBlob* psSkyUp = nullptr;  // (#2316令1方案①) 低RT合成上采样
                                   // blit PS(内联源,可选: 失败中低档
                                   // 全分辨率路径不回归)
    ID3DBlob* psTrail = nullptr;  // #2663 云轨迹场更新PS(文件源,可选:
                                   // 失败保留旧, 交互停用)
    void release();
};
/// 任意线程: 收集全族源码快照后**并行编译**产 blob(#2349; 源码经
/// getSourceCopy 锁内拷贝); 主三件套(vs/ps_clouds/ps_sky)失败返回 false。
bool compileShadersBg(ShaderBuild& b);
/// 主线程: 换装 (blob→Create*Shader+全成功才替换+建 CB/sampler;
/// 失败/不完整自清保留旧)。
void adoptShaders(ShaderBuild& b);
/// 后台编译原子闸。
bool tryBeginBgCompile();
void endBgCompile();
/// 首编后台派发 (无可用 shader 时; triedGen 失败闸防每帧重派)。
void kickBgCompile();

/// 仅预编译 HLSL → 磁盘 shader cache (无需 D3D 设备)。返回成功数 (3)。
int precompileShaders();

/// 首帧 Present 前预热 (shader/RT 预建, 避免出图后卡顿)
void warmUpForFirstFrame();

/// 当前帧是否应跑: 天气开 + 天空mask激活 + 特效未禁用
bool shouldRun();

/// 每帧渲染 (主循环在 mask sync 后、水波前调用)
void frame();

/// 演化相位 (CPU积分, 秒级; 供 ps_ocean 云影同步 #2100)
float morphPhase();

void shutdown();

} // namespace dx11sky

#endif
