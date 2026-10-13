// ============================================================================
// dx11_ocean_fft.h — FFT 海洋波场 compute 管线 (#2100 GodotOceanWaves 移植)
//
// 波场模拟: JONSWAP+TMA 谱 → 时间调制 → Stockham IFFT → 位移/法线/泡沫图。
// 每帧最多更新 1 个 cascade (负载均衡), 每级联更新率封顶 50Hz。
// 渲染端 (dx11_ocean/ps_ocean) 采样位移图 xyz + 法线图 (梯度, Jxx, 泡沫)。
// ============================================================================
#pragma once

struct ID3D11ComputeShader;

namespace dx11oceanfft {

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138 主线程帧路径永不做
// D3DCompile, 编译/报错期间旧 CS 继续跑波场 = 画面与UI不卡) ----
struct ShaderBuild {
    ID3D11ComputeShader* spectrum = nullptr;
    ID3D11ComputeShader* modulate = nullptr;
    ID3D11ComputeShader* butterfly = nullptr;
    ID3D11ComputeShader* fft = nullptr;
    ID3D11ComputeShader* transpose = nullptr;
    ID3D11ComputeShader* unpack = nullptr;
    ID3D11ComputeShader* evolve = nullptr;
    void release();
};
/// 任意线程: 编译 7 个 PASS_* CS 变体 (源码经 getSourceCopy 锁内拷贝);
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

// 安装期(--gen-shader-cache)预编译 7 个 CS 变体(宏前缀与运行期同构)。
// 返回成功编译数(全 7)。仅 D3DCompile+磁盘缓存, 不需要 D3D 设备。
int precompileShaders();

void shutdown();

} // namespace dx11oceanfft
