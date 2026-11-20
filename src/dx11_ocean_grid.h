#pragma once
// ============================================================================
// dx11_ocean_grid.h — 3D 海洋网格几何 pass (#2180 风主钦定方案B)
//
// 真·clipmap 焊接网格 (每 ring 独立栅格, 共享位置顶点重复条目 — VS 同 xz
// 采同位移 = 水密) + VS 采 FFT 位移图顶点位移 (参考 GodotOceanWaves
// water.gdshader vertex() 直译) — 波高物理量直接成为几何起伏 (mesh 波浪/
// 轮廓/视差/自遮挡)。生命周期并入 dx11_ocean 热重载链 (#10138)。
// ============================================================================
#ifdef FCC_USE_DX11

#include <cstddef>
#include <cstdint>

struct ID3D11ShaderResourceView;
struct ID3D11SamplerState;
struct ID3D11RenderTargetView;   // #2406 DrawCtx.rtv

namespace dx11oceangrid {

// 网格覆盖半径 (m): #10150 200m 取景标定 — ring cell 1.25/5/20m, 半宽
// 100/400/1600 (camH auto≈45-60m 时延伸至地平线) — shader r22.w 同值
constexpr float kGridRadius = 1600.0f;

// dx11_ocean::frame() 打包注入 (本模块不持有引用, 每帧现取)
struct DrawCtx {
    const void* cbData = nullptr;       // CBOcean (r22 就绪), 内部 Map+绑 b0
    size_t cbSize = 0;
    ID3D11ShaderResourceView* sceneSrv = nullptr;   // t0
    ID3D11ShaderResourceView* maskSrv = nullptr;    // t1 (Ripple)
    ID3D11ShaderResourceView* rippleSrv = nullptr;  // t2
    ID3D11ShaderResourceView* obstSrv = nullptr;    // t3
    ID3D11ShaderResourceView* histSrv = nullptr;    // t4
    ID3D11ShaderResourceView* partSrv = nullptr;    // t5
    ID3D11ShaderResourceView* worleySrv = nullptr;  // t6
    ID3D11ShaderResourceView* dispSrv = nullptr;     // t7 (+VS 采样)
    ID3D11ShaderResourceView* normSrv = nullptr;     // t8
    ID3D11ShaderResourceView* skyMaskSrv = nullptr;  // t9
    ID3D11ShaderResourceView* shoreSrv = nullptr;    // #10150 岸距离场 R32F
                                                     // (PS t10 + VS t1)
    ID3D11ShaderResourceView* deformSrv = nullptr;   // #2191 布料变形场 (PS t11;
                                       // null=布料未激活, shader deformOn=0 不采样)
    ID3D11ShaderResourceView* trailSrv = nullptr;   // #2663 云轨迹交互场 (PS t13;
                                       // null=交互未激活, shader cloudBrushOn=0 不采样)
    ID3D11ShaderResourceView* trailRadSrv = nullptr;   // #2730 笔迹半径记录场 (PS t14;
                                       // null=未激活, 半径采样返回0 → 带体不生成)
    ID3D11ShaderResourceView* waterLutSrv = nullptr;  // #2795 水线LUT (PS t15;
                                       // null=回退逐像素8次mask二分)
    ID3D11ShaderResourceView* cloudShadSrv = nullptr; // #2795 云影LUT (PS t16;
                                       // null=回退实时oceanCloudDensity)
    ID3D11ShaderResourceView* radLutSrv = nullptr;    // #2795 天空辐射LUT (PS t17;
                                       // null=回退skSkyRadiance解析链)
    ID3D11SamplerState* sampClamp = nullptr;        // s0/s1 (CLAMP, 同 dx11_ocean)
    ID3D11SamplerState* sampWrap = nullptr;         // PS s2 WRAP+LINEAR (泡沫/fbm场)
    int w = 0, h = 0;
    ID3D11RenderTargetView* rtv = nullptr;  // #2406 目标RT (null=主RT; 中档低RT传低RTV,
                                            // DSV按w/h建 — 必须与实际绘制目标匹配)
    bool wireframe = false;  // #2180 风主令: 实体pass后追加青色mesh线框叠加pass
};

/// 后台线程 (dx11_ocean compileShadersBg 调用): 编译 vs_ocean_grid/
/// ps_ocean_grid + 建输入布局, 产物暂存待 adoptGrid。返回成败。
bool compileGridBg();

/// 主线程 (dx11_ocean adoptShaders 调用): 换装后台产物 + 懒建设备资源。
void adoptGrid();

/// #2233 分帧版换装: frame() 每帧推一步 (VS+IL→PS→mesh+states) —
/// VS/PS Create 各含 ~200ms 驱动同步 JIT, 一次全链挤一帧 = 出图后
/// 大幅冻结; 分帧后每帧 ≤~250ms, 未 ready 期间 draw 走全屏版语义。
/// 新 blob 到达沿(热重载重建)自动重置从头分帧; Create 失败停当前步
/// 下帧重试(自愈语义不变)。
void adoptGridStep();

/// ready = shader/IL/VB/IB/state 全就绪 (否则 draw 早退)
bool ready();

/// #2218 调试导出 (RPC ocean.grid_export): 网格结构快照
struct MeshInfo {
    float cell[3];        // 各环 cell 米 (×meshMul 后实际值)
    float half[3];        // 各环半宽 米
    int ringIndices[3];   // 各环索引数
    int vertCount = 0;
    int idxCount = 0;
    float meshMul = 0;    // 当前 LOD 倍率
    bool meshReady = false;
};
MeshInfo meshInfo();

/// 帧末绘制到当前 RT (调用方已绑 rtv+viewport)。
void draw(const DrawCtx& ctx);

/// #2218 SO 顶点坐标导出 (风主令: grid数据=顶点坐标): 连续 N 帧把 VS 输出
/// 的每顶点世界坐标 (float32 xyz, 顶点序=VB 序) 流输出落盘 dir/vNNNN.f32
/// (尾附帧时刻文本)。GS=gs_ocean_grid_so.hlsl 直通 (NO_RASTERIZED_STREAM,
/// 零像素零画面劫持)。
void startGridSo(int frames, const char* dir);
bool gridSoStatus(int* done, int* total, const char** err);

void shutdown();

} // namespace dx11oceangrid

#endif
