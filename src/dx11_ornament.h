#pragma once
// ============================================================================
// dx11_ornament.h — 挂饰 GPU Pixel Shader 摆动
//
// 挂饰为纯 GPU 后处理(非 CPU PBD 布料):
//   每个挂饰线框单独栅格化 R8 mask → 独立 SRV 上传 GPU;
//   每帧截屏(sceneTex) → mask 内按悬挂点做摆动位移采样 → 写回 RTV。
//
// 类型自动识别 (按线框形状/大小, CPU 一次性随签名缓存):
//   Chain 链条     — 细长(aspect>1.6)或其余全部: 悬点摆动 +
//                    链身弯曲波传播(甩尾)
//   Tassel 吊穗    — 倒三角(上重下轻): 顶部惯性主导, 下端高频微颤
//   (无摆锤/吊坠类型 — 该类线框一律按链条处理)
//
// 风源: 与 dx11_sway 同一合成 (微风 + 声浪)。
// ============================================================================

struct ID3D11VertexShader;
struct ID3D11PixelShader;
#include <d3dcommon.h>  // ID3DBlob (SDK 里是 ID3D10Blob 的 typedef, 不可前向声明)

namespace dx11orn {

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138 主线程帧路径永不做
// D3DCompile; 编译/报错期间旧 shader 继续渲染 = 画面与UI不卡) ----
// (#2349) blob 模式(同 ocean #2180): bg 纯 D3DCompile 产 blob, 零设备
// Create* 调用(#2217/#2228铁律); Create* 归主线程 adoptShaders。
struct ShaderBuild {
    ID3DBlob* vs = nullptr;   // ripples/vs_top_left (共享)
    ID3DBlob* ps = nullptr;   // ornament/ps_ornament
    void release();
};
/// 任意线程: 收集源码快照后**并行编译**产 blob(#2349); 失败返回 false。
bool compileShadersBg(ShaderBuild& b);
/// 主线程: 换装 (blob→Create*Shader, 全成功才替换+建 CB/sampler;
/// 失败/不完整自清保留旧)。
void adoptShaders(ShaderBuild& b);
/// 后台编译原子闸。
bool tryBeginBgCompile();
void endBgCompile();
/// 首编后台派发 (无可用 shader 时; triedGen 失败闸防每帧重派)。
void kickBgCompile();

struct Params {
    // 风源合成结果 (图片UV空间: +u=右, +v=下)
    float windDirX = 0.0f;        // 合成风向单位向量 X
    float windDirY = 0.0f;        // 合成风向单位向量 Y
    float windAmp = 0.0f;         // 风力归一化 0~1 (tanh饱和后)
    float windTurb = 0.0f;        // 湍流调幅 0~2
    float gustAmp = 0.0f;         // 阵风增强 0~1.5 (声浪)
    // 摆动位移幅度 (UV): 满风时最大摆幅
    // 可见性约束: 摆幅<1.8%图片宽时屏上不可见(参照 sway 可见性经验定标)
    // (#3417) 拖拽惯性增强: 摆幅上调逼近ornAmax软限幅上限, 拖拽晃动更显著
    float chainBend = 0.038f;     // 链条: 甩尾幅度
    float tasselBend = 0.036f;    // 吊穗: 末端高频微颤幅度
    // 拖拽惯性直驱水平位移偏置
    // (-1~1, 已tanh归一; 绕过风向合成包络 — CPU端快攻慢衰平滑后进cb.r7.z)
    float impulseX = 0.0f;
};

/// 仅预编译 ornament HLSL → 磁盘 shader cache（无需 D3D 设备）。返回成功数。
int precompileShaders();

/// 当前帧是否应跑挂饰摆动: 存在挂饰线框且特效未禁用
bool shouldRun();

/// 每帧渲染 (main_dx11 在 sway 之后调用)
void frame(const Params& p);

/// 立即释放资源 (程序退出)
void shutdown();

} // namespace dx11orn

