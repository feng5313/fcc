#pragma once
// ============================================================================
// dx11_sway.h — #1694 树林/草地 随风摆动 (DX11 纯GPU后处理)
//
// 在 image+softbody+ripples 画完后执行:
//   截屏(sceneTex) → mask内UV位移采样 → 不透明写回 RTV
// 风源合成复用 #1652 水波模型: 面板风(风力/风向/湍流) + 微风 + 声浪
// ============================================================================
#ifdef FCC_USE_DX11

#include <vector>

struct ImDrawList;

namespace dx11sway {

struct Params {
    // 风源合成结果 (图片UV空间: +u=右, +v=下)
    float windDirX = 0.0f;        // 合成风向单位向量 X
    float windDirY = 0.0f;        // 合成风向单位向量 Y
    float windAmp = 0.0f;         // 风力归一化 0~1 (tanh饱和后)
    float windSpeed = 0.0f;       // 合成风等效风速 (m/s 量级; 微风+声浪矢量模)
                                  //   #8206: <3 → 草频率固定0.5Hz; ≥3 → 0.5~2Hz
    float windTurb = 0.0f;        // 湍流调幅 0~2
    float gustAmp = 0.0f;         // 阵风增强 0~1.5 (声浪)
    // 弯曲位移幅度 (UV): 满风时顶部最大位移 — v3 可见性重构 (v2 0.006 不可见)
    // #8056 风主: 树顶晃动幅度 = 同等尺寸柔体晃动幅度的 1/5
    //   (v6 前 0.018 满风顶摆≈70px@4K 过大; 0.0038 ≈ 14px@4K 刚性树感)
    // #1694 r29d #8159 树弹簧: 增益为常数, 幅度=θ 固有输出 —
    //   旧 ×ampSafe(风幅) 语义废除 (声浪风幅波动直接重调制摆幅=抽搐;
    //   风停归零=惯性衰减不可见)。顶摆=θ_ss(≈0.035rad)×树高×55×增益
    //   ≈ 10px@4K @ 0.010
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

/// 线框层叠加: 识别出的树林/草地物理数据曲线 (#1694 风主指示)
///   树冠深绿封闭轮廓/树干橙/柳枝亮黄绿/草叶浅绿; 坐标系与线框 anchors 一致
void drawPhysicsCurvesOverlay(struct ImDrawList* dl, float centerX,
                              float centerY, float dispW, float dispH,
                              float rotationDeg);

/// 物理数据贝塞尔段 (CPU 导出用 — 风主#1694: fb-test 导出图必须可见
///   树/草物理数据; drawPhysicsCurvesOverlay 屏显已停用, 导出走此接口)
///   坐标=图片 UV; rgb=按 CurveKind 预着色 (树干黄/树冠草绿)
struct PhysCurveSeg {
    float x0, y0, cx1, cy1, cx2, cy2, x1, y1;
    unsigned char r, g, b;
};
bool getPhysicsCurves(std::vector<PhysCurveSeg>& out);

/// 立即释放资源 (程序退出)
void shutdown();

} // namespace dx11sway

#endif
