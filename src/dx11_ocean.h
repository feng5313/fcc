#pragma once
// ============================================================================
// dx11_ocean.h — 3A 海洋/湖泊水体 DX11 后处理 pass (水波特效进阶版)
//
// 在 天空pass+水波仿真 之后执行:
//   截屏(含天空) → 水面线框 mask 内以 Gerstner 海洋渲染替换写回 RT
//   波浪交互: 常规波与粒子波分通道传播，雨波解析求解
// 启用时水波模块仅保留仿真 (渲染由本模块接管, 见 dx11ripples 抑制接口)。
// ============================================================================

#include <d3dcommon.h>  // ID3DBlob (SDK 里是 ID3D10Blob 的 typedef, 不可前向声明)
#include <string>

struct ID3D11VertexShader;
struct ID3D11PixelShader;

namespace dx11ocean {

// CBOcean 字节数唯一权威 (dx11_ocean.cpp CBOcean 定义 + static_assert 校验;
// dx11_ocean_grid 独立 CB 与布局门控消费) — CB 扩容必须三处同步,
// 否则 grid pass 布局门控早退 = 海洋整块不绘制 (#3028 r26 432B)。
constexpr size_t kCBOceanBytes = 432;
constexpr int kCBOceanFloats = kCBOceanBytes / 4;

// #2180 崩溃根修推广: bg 线程只产 blob (零设备调用), Create 收归主线程
struct ShaderBuild {
    ID3DBlob* vs = nullptr;
    ID3DBlob* ps = nullptr;
    ID3DBlob* psSurface = nullptr;   // #10284 波面信息图 (可选, 失败不阻断)
    ID3DBlob* psUp = nullptr;        // #2281 I4 中档1/4分辨率上采样 (可选, 失败不阻断)
    ID3DBlob* psWaterLut = nullptr;  // #2795 水线LUT (可选, 失败回退逐像素二分)
    ID3DBlob* psCloudShadLut = nullptr;  // #2795 云影LUT (可选, 失败回退实时计算)
    ID3DBlob* psRadLut = nullptr;    // #2795 天空辐射LUT (可选, 失败回退解析链)
    void release();   // 释放全部对象并归零
};
/// 任意线程: 编译 vs_full/ps_ocean (源码经 getSourceCopy 锁内拷贝);
/// 失败返回 false (错误文本见 dx11LastShaderError)。
bool compileShadersBg(ShaderBuild& b);
/// 主线程: 换装 (全成功才替换旧对象并建 CB/sampler; 失败/不完整自清保留旧)。
void adoptShaders(ShaderBuild& b);
/// 后台编译原子闸 (true=获得编译权, 调用方须在结束时 endBgCompile)。
bool tryBeginBgCompile();
void endBgCompile();
/// 首编后台派发 (无可用 shader 时; triedGen 失败闸防每帧重派风暴)。
void kickBgCompile();
/// 安装期(--gen-shader-cache)预编译 ocean shader。仅 D3DCompile+磁盘缓存。
int precompileShaders();

/// 首帧 Present 前预热
void warmUpForFirstFrame();

/// 当前帧是否应跑: 海洋开 + 水面mask激活 + 特效未禁用
bool shouldRun();

/// 每帧渲染 (主循环在水波 frame 之后调用)
void frame(float rainIntensity);

/// SSR 历史帧更新 (#9642-5): Present 前由主循环调用 — 复制交换链后台缓冲
/// (含本帧全部动态特效: 天空/云/海洋/粒子) 到历史纹理, 供下一帧 SSR 反射
void updateHistory();

/// 粒子overlay纹理注入 (#9657): 折射底部合成水下粒子(鱼群); 主循环在
/// frame() 前传入 (srv=nullptr 关闭; flip=interop纹理上下翻转标记;
/// ox/oy/ow/oh=overlay绘制矩形(窗口像素) — 纹理按该矩形映射, 图片非满
/// 窗时 screenUV≠纹理UV, 必须用矩形换算)
void setParticleOverlay(void* srv, bool flipY, int ox, int oy, int ow, int oh);

/// #10284 波面信息图 SRV (RGBA16F 512², 图片UV域): R=叠加波面高度m(grid面
/// +FFT主/细节+交互波, 岸坡截断), G/B=浮力方向(法线)xz, A=水流速度m/s
/// (A<0=非水面无效; 流向=全局 flowXZ 方向)。海洋未运行/资源未就绪=nullptr。
void* surfaceInfoSrv();

/// #2795 性能: 波面信息图空载门控 — 无粒子浮力消费者时 main 注入 false,
/// ocean 帧跳过 surfmap 绘制 (512² 每帧 ~0.18ms GPU); 有粒子恢复绘制。
void setSurfaceInfoWanted(bool wanted);

/// #10287 本帧海洋几何地平线 (图片v; cb.oceanHorizon — 浮叶贴面锚定用,
/// 与渲染水面同源, 区别于天气天际线 horizonV)。海洋未运行返回 -1。
float oceanHorizonV();

/// #2795 性能: 天空辐射 LUT SRV (257×129 RGBA16F, 每帧海洋帧重绘;
/// ps_sky 大气基底查表用, A=0 未就绪由消费端回退解析链)。未建=nullptr。
void* radLutSrv();

/// #2218 水流平流累计偏移 (世界xz m, CPU积分 u·dt — r23.zw 同源;
/// grid_export 诊断链重建采样域用)。
void flowOffset(float& x, float& z);

/// #2218 逐帧突发采集: 连续 frames 渲染帧在网格 draw 前快照
/// CBOcean 416B + FFT位移图 mips[firstMip..9] (两级联, GPU真实字节)
/// + 墙钟/FFT钟 → 内存, 完成后落盘 dir (bNNN_cb.f32/bNNN_mips.f32/
/// burst.json)。任意线程发起 (下一帧生效); 重复调用重启采集。
void startBurst(int frames, int firstMip, const char* dir);

/// #2218 突发采集状态 (captured=target 且 running=false = 完成已落盘)
struct BurstStatus {
    bool running = false;
    int captured = 0;
    int target = 0;
    std::string dir;
    std::string error;
};
BurstStatus burstStatus();

/// #2218 最近一帧 CBOcean 真实字节快照 (108 floats / 432B; 海洋未跑全零)
void cbSnapshot(float out[108]);

void shutdown();

} // namespace dx11ocean

