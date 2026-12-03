// ============================================================================
// dx11_ocean_fft.h — FFT 海洋波场 compute 管线 (#2100 GodotOceanWaves 移植)
//
// 波场模拟: JONSWAP+TMA 谱 → 时间调制 → Stockham IFFT → 位移/法线/泡沫图。
// 每帧最多更新 1 个 cascade (负载均衡), 每级联更新率封顶 50Hz。
// 渲染端 (dx11_ocean/ps_ocean) 采样位移图 xyz + 法线图 (梯度, Jxx, 泡沫)。
// ============================================================================
#pragma once

#include <d3dcommon.h>  // ID3DBlob (SDK 里是 ID3DBlob 的 typedef, 不可前向声明)

#include <cstdint>
#include <vector>

struct ID3D11ComputeShader;

namespace dx11oceanfft {

// #2180 崩溃根修推广: bg 线程只 D3DCompile 产 blob (零设备调用 — 设备
// Create* 与主线程 Present 并发在 NVIDIA 驱动有崩溃路径), Create 收归
// 主线程 adoptShaders
struct ShaderBuild {
    ID3DBlob* spectrum = nullptr;
    ID3DBlob* modulate = nullptr;
    ID3DBlob* butterfly = nullptr;
    ID3DBlob* fft = nullptr;
    ID3DBlob* transpose = nullptr;
    ID3DBlob* unpack = nullptr;
    ID3DBlob* evolve = nullptr;
    ID3DBlob* foamInject = nullptr;   // #2990 PASS_FOAM_INJECT (沫场注入)
    void release();
};
/// 任意线程: 编译 8 个 PASS_* CS 变体 (源码经 getSourceCopy 锁内拷贝);
/// 失败返回 false。
bool compileShadersBg(ShaderBuild& b);
/// 主线程: 换装 (全部成功才替换; 失败/不完整自清保留旧)。
void adoptShaders(ShaderBuild& b);
/// 后台编译原子闸。
bool tryBeginBgCompile();
void endBgCompile();
/// 首编后台派发 (无可用 CS 时; triedGen 失败闸防每帧重派)。
void kickBgCompile();

// 主循环海洋帧内调用 (每帧): 调度并派发 compute 管线。
// enabled=false 零开销早退 (海洋关闭)。
void frameUpdate(bool enabled);

// 位移图 SRV (Texture2DArray rgba16f: xyz=位移, 模拟就绪前 nullptr)
void* displacementSrv();
// 法线图 SRV (Texture2DArray rgba16f: xy=梯度, z=Jxx, w=泡沫)
void* normalSrv();
// 模拟就绪 (资源+着色器编译完成, 至少跑过一个 unpack)
bool ready();

// 级联参数快照 (渲染端 cbuffer 用): uvScale=1/tile, disp/normScale
struct CascadeInfo {
    float uvScaleX = 0, uvScaleY = 0;
    float dispScale = 0, normScale = 0;
};
CascadeInfo cascadeInfo(int i);

// #2990 沫源注入: 浮体水线接触沫 → FFT 泡沫场 (foamBuf, 级联0)。
// injectFoamGrid: 主线程 (main_dx11 drain kind=4) — 参数=网格uv域
// (调用端完成 图片uv→ray→xz−flowOff→·uvScale 变换, 与 ps_ocean 采样
// 严格同源); sigmaUV=σ米×uvScale; staging≤64, bank 无关。
// flushFoamInjections: ocean frame 每帧调 (frameUpdate 后) — 派发
// PASS_FOAM_INJECT 高斯 splat, 沫此后与白帽源同场演化(衰减/消散)。
void injectFoamGrid(float u, float v, float sigmaUV, float strength);
void flushFoamInjections();

// 安装期(--gen-shader-cache)预编译 7 个 CS 变体(宏前缀与运行期同构)。
// 返回成功编译数(全 7)。仅 D3DCompile+磁盘缓存, 不需要 D3D 设备。
int precompileShaders();

// ---- #2218 调试导出 (RPC ocean.grid_export 消费) ----
// 级联运行期参数快照 (谱参数/增益/模拟钟)
struct CascadeDebug {
    float tile = 0;        // tile 边长 m
    float windSpeed = 0;   // 谱风速 m/s
    float angle = 0;       // 风向 rad (世界xz)
    float alpha = 0, wp = 0;   // JONSWAP α / 峰频
    float whitecap = 0;    // 白帽门槛
    float foamAmount = 0;  // Godot 0-10
    float dispScale = 0, normScale = 0;
    float time = 0;        // 模拟钟
    float acc = 0;         // 更新累计
    bool dirty = false;
};
int debugMapSize();        // FFT 分辨率 N
int debugCascadeCount();   // 级联数
float debugDepth();        // 水深常量
void cascadeDebug(int i, CascadeDebug& out);
/// 主线程: 位移/法线图全级联回读为 float (RGBA×N×N×C 顺序;
/// 未就绪/回读失败返回 false)。字段语义同 t7/t8 注释。
bool readbackFields(std::vector<float>& disp, std::vector<float>& norm);

/// #2409 调试: 谱纹理回读 (级联0 slice0, float[N*N*4] R32G32B32A32 直拷)。
/// which: 0=cur[read侧] (modulate 实际采样), 1=tgt (spectrum 目标谱)。
bool readbackSpectrumF32(int which, std::vector<float>& out);

/// #2218 主线程: 位移图 mip 范围回读 (burst 逐帧快照)。输出布局
/// float[级联c][mip m][y][x][RGBA] (c 外层, m 从 mip0 计); mapSize=mip0 尺寸。
/// 未就绪/失败返回 false。
bool readbackDispMips(int mip0, int mip1, std::vector<float>& out,
                      int& mapSize);

void shutdown();

} // namespace dx11oceanfft
