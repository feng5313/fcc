#pragma once
// ============================================================================
// dx11_sway.h — 树林/草地 随风摆动 (DX11 纯GPU后处理)
//
// 在 image+softbody+ripples 画完后执行:
//   截屏(sceneTex) → mask内UV位移采样 → 不透明写回 RTV
// 风源合成复用水波模型: 面板风(风力/风向/湍流) + 微风 + 声浪
// ============================================================================
#ifdef FCC_USE_DX11

#include <vector>

struct ImDrawList;
struct ID3D11VertexShader;
struct ID3D11PixelShader;
struct ID3D11ComputeShader;
#include <d3dcommon.h>  // ID3DBlob (SDK 里是 ID3D10Blob 的 typedef, 不可前向声明)

namespace dx11sway {

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138 主线程帧路径永不做
// D3DCompile; 编译/报错期间旧 shader 继续渲染 = 画面与UI不卡) ----
// (#2349) blob 模式(同 ocean #2180): bg 纯 D3DCompile 产 blob, 零设备
// Create* 调用(#2217/#2228铁律); Create* 归主线程 adoptShaders。
struct ShaderBuild {
    ID3DBlob* vs = nullptr;      // ripples/vs_top_left (共享)
    ID3DBlob* ps = nullptr;      // sway/ps_sway
    ID3DBlob* solverCS = nullptr;  // ps_sway @csSwaySolver 弹簧积分器
    void release();
};
/// 任意线程: 收集源码快照后**并行编译**产 blob(#2349); 失败返回 false。
bool compileShadersBg(ShaderBuild& b);
/// 主线程: 换装 (blob→Create*Shader, 全成功才替换; 失败/不完整自清保留旧)。
void adoptShaders(ShaderBuild& b);
/// 后台编译原子闸。
bool tryBeginBgCompile();
void endBgCompile();
/// 首编后台派发 (渲染 shader 或 solver CS 缺失时; triedGen 失败闸)。
void kickBgCompile();

struct Params {
    // 风源合成结果 (图片UV空间: +u=右, +v=下)
    float windDirX = 0.0f;        // 合成风向单位向量 X
    float windDirY = 0.0f;        // 合成风向单位向量 Y
    float windAmp = 0.0f;         // 风力归一化 0~1 (tanh饱和后)
    float windSpeed = 0.0f;       // 合成风等效风速 (m/s 量级; 微风+声浪矢量模)
                                  //   <3 → 草频率固定0.5Hz; ≥3 → 0.5~2Hz
    float windTurb = 0.0f;        // 湍流调幅 0~2
    float gustAmp = 0.0f;         // 阵风增强 0~1.5 (声浪)
    // 弯曲位移幅度 (UV): 满风时顶部最大位移
    // 约束: 树顶晃动幅度 ≈ 同等尺寸柔体晃动幅度的 1/5 (0.0038 ≈ 14px@4K,
    //   刚性树感; 取值过大如 0.018 满风顶摆≈70px@4K 失真)
    // 树弹簧: 增益为常数, 幅度=θ 固有输出 (θ 不再乘风幅 — 声浪风幅波动
    //   直接重调制摆幅=抽搐, 风停归零使惯性衰减不可见)。
    //   顶摆=θ_ss(≈0.035rad)×树高×55×增益 ≈ 10px@4K @ 0.010
    float forestBend = 0.010f;    // 树弹簧角→位移增益 (常数)
    float grassBend = 0.0056f;    // 草位移增益 (风幅响应在 bladeTheta 场内)
};

/// 仅预编译 sway HLSL → 磁盘 shader cache（无需 D3D 设备）。返回成功数。
int precompileShaders();

/// 当前帧是否应跑摆动: 存在 树林/草地 mask 且特效未禁用
bool shouldRun();

/// 识别是否已完成且数据有效 (fb-test 等自动测试的推进门控)
bool recogValid();

/// 每帧渲染 (main_dx11 在 ripples 之后调用)
void frame(const Params& p);

/// 物理数据仅作识别数据管线使用 (摆动实体/茎线/JSON·叠加图审计导出同源);
///   无叠加显示接口。

/// 立即释放资源 (程序退出)
void shutdown();

} // namespace dx11sway

#endif
