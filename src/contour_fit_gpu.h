// ============================================================================
// contour_fit_gpu.h — 自动匹配轮廓 纯GPU管线接口 (D3D11 Compute)
//
// 算法 (需求#9875): 线框弧长均匀取N点(8~128, 与粒度成反比)作魔术棒种子,
// GPU上全部种子并发容差生长(扫描线标签传播) → 匹配像素并集 = 环绕线框的
// 环; 环内侧边界(线框内部~U包围区)=收缩, 环外侧边界(窗口边界可达~U区)=
// 外扩; 边界像素提取 → CPU Moore追踪成有序闭环(供贝塞尔拟合)。
// 专用D3D11设备(独立于渲染线程), 线程安全(内部互斥)。
// ============================================================================
#pragma once

#include <imgui.h>
#include <cstdint>
#include <vector>

namespace contourGpu {

struct Params {
    float tolerance = 32.0f; // 容差 0~255 (YCbCr距离²阈值)
    float feather = 0.0f;    // 羽化半径px 0~50 (mask高斯σ=r/2, 0.5等值线)
    float precision = 2.0f;  // 粒度 0.1~3.0 (决定N: N=clamp(64/粒度,8,128))
    int mode = 1;            // 1=外扩(环外侧边界) 0=收缩(环内侧边界)
    float hueWeight = 0.0f;  // HSV多维判据权重(全0=纯YCbCr)
    float satWeight = 0.0f;
    float valWeight = 0.0f;
};

// poly: 闭合线框多边形(全图像素坐标); rgba: W×H×4 (RGBA8)
// 成功: outBoundary=有序闭环像素序列(全图像素坐标, 起点任意),
//       *snapRatio(可选)=线框弧长采样点落入环内比例(诊断)
// 失败返回false (GPU不可用/匹配溢出图像边界/边界退化)
bool fitContourGpu(const std::vector<ImVec2> &poly, const uint8_t *rgba,
                   int W, int H, const Params &p,
                   std::vector<ImVec2> &outBoundary, float *snapRatio = nullptr);

// 安装期(--gen-shader-cache)预编译 8 个 CS(仅 DX11 构建, 定义于
// FCC_USE_DX11 下)。返回成功编译数(全 8)。不需要 D3D 设备。
#ifdef FCC_USE_DX11
int precompileShaders();
#endif

} // namespace contourGpu
