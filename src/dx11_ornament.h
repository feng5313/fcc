#pragma once
// ============================================================================
// dx11_ornament.h — #1697 挂饰 GPU Pixel Shader 摆动
//
// 挂饰不再作为特殊布料(CPU PBD), 改为纯 GPU 后处理:
//   每个挂饰线框单独栅格化 R8 mask → 独立 SRV 上传 GPU;
//   每帧截屏(sceneTex) → mask 内按悬挂点做摆动位移采样 → 写回 RTV。
//
// 类型自动识别 (#8025, 按线框形状/大小, CPU 一次性随签名缓存):
//   Chain 链条     — 细长(aspect>1.6)或上平下平(#8264珠帘): 悬点摆动 +
//                    链身弯曲波传播(甩尾)
//   Pendant 吊坠   — 上尖矮小/水滴/菱形(小): 绕悬点整体刚性小幅摆动+回弹
//   Pendulum 摆锤  — ★#8264 仅上尖(顶1控制点)且高>0.15: 惯量大, 慢速大幅摆
//   Tassel 吊穗    — 倒三角(上重下轻): 顶部惯性主导, 下端高频微颤
//
// 风源: 与 #1694 dx11_sway 同一合成 (微风 + 声浪)。
// ============================================================================
#ifdef FCC_USE_DX11

namespace dx11orn {

struct Params {
    // 风源合成结果 (图片UV空间: +u=右, +v=下)
    float windDirX = 0.0f;        // 合成风向单位向量 X
    float windDirY = 0.0f;        // 合成风向单位向量 Y
    float windAmp = 0.0f;         // 风力归一化 0~1 (tanh饱和后)
    float windTurb = 0.0f;        // 湍流调幅 0~2
    float gustAmp = 0.0f;         // 阵风增强 0~1.5 (声浪)
    // 摆动位移幅度 (UV): 满风时最大摆幅
    // #1697v3 可见性放大 (v2 0.010~0.014 → 屏上仅3~5px, 风主实测"毫无摆动";
    // 参照 sway v3 可见性经验: <1.8% 图片宽不可见)
    // ★#8073/#8078: 档位定标 — 实测过多大与过小两轮反馈, 取v6.0值×0.75折中
    float chainBend = 0.0225f;    // 链条: 甩尾幅度
    float pendantBend = 0.0195f;  // 吊坠: 整体摆幅
    float pendulumBend = 0.027f;  // 摆锤: 大幅慢摆
    float tasselBend = 0.021f;    // 吊穗: 末端高频微颤幅度 (#8025)
    // #8029二轮(#8025实测v4无效后重构): 拖拽惯性直驱水平位移偏置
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

#endif
