// ============================================================================
// dx11_ocean_fft.h — FFT 海洋波场 compute 管线 (#2100 GodotOceanWaves 移植)
//
// 波场模拟: JONSWAP+TMA 谱 → 时间调制 → Stockham IFFT → 位移/法线/泡沫图。
// 每帧最多更新 1 个 cascade (负载均衡), 每级联更新率封顶 50Hz。
// 渲染端 (dx11_ocean/ps_ocean) 采样位移图 xyz + 法线图 (梯度, Jxx, 泡沫)。
// ============================================================================
#pragma once

namespace dx11oceanfft {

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
