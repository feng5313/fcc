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
    float tolerance = 32.0f; // 容差 0~255 (YCbCr距离²阈值; 语义模式下=识别严格度, 越大越宽松)
    float feather = 0.0f;    // 羽化半径px 0~50 (mask高斯σ=r/2, 0.5等值线)
    float precision = 2.0f;  // 粒度 0.1~3.0 (决定N: N=clamp(64/粒度,8,128))
    int mode = 1;            // 1=外扩(环外侧边界) 0=收缩(环内侧边界)
    float hueWeight = 0.0f;  // HSV多维判据权重(全0=纯YCbCr)
    float satWeight = 0.0f;
    float valWeight = 0.0f;
    int semantic = 0;        // #2272 语义识别: 0=魔术棒容差模式; 否则=ObjectKind
                             // (Water=1/Sky=2/Face=6/Forest=7/Grass=8) — GPU逐像素
                             // 类别打分(lightcraft天空启发式+经典肤色/植被/水面域),
                             // 魔术棒生长判据改为 分数≥阈值(容差映射严格度)
};

// poly: 闭合线框多边形(全图像素坐标); rgba: W×H×4 (RGBA8)
// 成功: outBoundary=有序闭环像素序列(全图像素坐标, 起点任意),
//       *snapRatio(可选)=线框弧长采样点落入环内比例(诊断)
// 失败返回false (GPU不可用/匹配溢出图像边界/边界退化)
bool fitContourGpu(const std::vector<ImVec2> &poly, const uint8_t *rgba,
                   int W, int H, const Params &p,
                   std::vector<ImVec2> &outBoundary, float *snapRatio = nullptr);

// 安装期(--gen-shader-cache)预编译 12 个 CS(仅 DX11 构建, 定义于
// FCC_USE_DX11 下)。返回成功编译数(全 12)。不需要 D3D 设备。
#ifdef FCC_USE_DX11
int precompileShaders();

// ============================================================================
// #2228 主线程零编译 — 首次初始化与"contour"组热重载全后台化:
// 旧路径 initGpuOnce 在照片编辑首次轮廓时于主线程同步建设备+编 8 CS
// (冷编译秒级/撞后台编译风暴 ShBuild 锁 = UI卡死); 且 contour 组从未
// registerGroup → 编辑 contour shader 弹假"已重载"toast 无实际重建。
// ============================================================================
/// 首次后台初始化(幂等): 后台线程建设备+编 11 CS → 主线程建对象置就绪;
/// 未就绪期间 fitContourGpu 返回 false(调用方操作失败重试, 主线程零阻塞)。
void kickBgInit();

/// #2272 会话期设备重建: 释放全部contour GPU资源+关闭专用设备并置未就绪
/// (NVIDIA驱动在多次fit后VA累积→随机c0000005崩溃实测; 每8次fit后由窗口
/// 调用一次, 下次fit自动kickBgInit后台重建, 期间窗口自动重试接管)。
void resetGpu();

/// contour 组热重载: 后台编译 11 CS blob(纯 D3DCompile, 专用设备未建时
/// 返回 true 空 build=静默跳过 — 功能从未使用则无可重建对象, 下次
/// kickBgInit 读新源码) + 主线程换装(全成功才替换, 失败保留旧)。
/// cs[i] = 不透明 ID3DBlob*(本头被curve等广泛包含, 不引入DX头; 实现内还原)
struct ContourBuild {
    void* cs[12] = {};  // 顺序与实现内 kCsRels 一致; 空指针=该CS未产出
    void release();
};
bool tryBeginBgCompile();
void endBgCompile();
bool compileShadersBg(ContourBuild& b);
void adoptShaders(ContourBuild& b);
#endif

} // namespace contourGpu
