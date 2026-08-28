#pragma once
// ============================================================================
// DX11 图片区域水波 — jquery.ripples 后处理 (MIT 算法)
// https://github.com/sirxemic/jquery.ripples
//
// 在 image+softbody 画完后、粒子 overlay 之前:
//   resolve RT → 扭曲替换写回 RTV (不透明替换, 不是 alpha blend 盖层)
// ============================================================================
#ifdef FCC_USE_DX11

#include "fx_curve_mask.h"

namespace dx11ripples {

struct Params {
    // jquery.ripples: 高度场=图片 UV; drop/render 同一图片空间
    // moveStrength=0.01, clickStrength=0.14, dropRadius=20, perturbance=0.03 @ 60Hz
    // damp=0.995 (速度衰减)
    float dropRadiusPx = 20.0f;
    float perturbance = 0.03f;
    float strengthScale = 1.0f;
    float damp = 0.995f;
    // 0=俯视圆波; 1=全图透视: 波纹压扁为宽8×高1 (不限制区域/高度; 落点随高度减小)
    float perspective = 1.0f;
    float waveSpeed = 1.0f;
    int resolution = 256;
    // 光照参数 (影响高光亮度): 从 ParticleUI/ParticleSystem 传入
    float lightRoll = 80.0f;       // 光源水平方位角 (度)
    float lightPitch = 80.0f;      // 光源俯仰角 (度)
    float lightStr = 1.0f;         // 光照强度: 0=无高光, 1=默认, 2=强
    float ambientCoef = 1.0f;      // 环境光系数: 0~2
    float ambientLum = 0.5f;       // 全图平均亮度 (envAmbient RGB 的灰度值): 0~1
    // #1652 风生微波 (渲染层): 环境 风力/风向/湍流 + 微风/声浪 叠加 → 定向毛细波
    float windDirX = 0.0f;         // 合成风向单位向量 X (图片UV空间: +u=右)
    float windDirY = 0.0f;         // 合成风向单位向量 Y (图片UV空间: +v=下)
    float windAmp = 0.0f;          // 微波斜率幅值 0~0.07 (0=无风无微波)
    float windTurb = 0.0f;         // 湍流调幅 0~2 (微波区域空间不均匀)
    float gustAmp = 0.0f;          // 阵风增强 0~1.5 (声浪→波幅增强+相位加速)
};

/// 仅预编译水波 HLSL → 磁盘 shader cache（无需 D3D 设备）。返回成功数。
int precompileShaders();

/// 首帧 Present 前预热: 确保 shader/高度场已创建, 避免出图后首帧编译/建纹理卡顿
void warmUpForFirstFrame();

/// 当前帧是否应跑水波高度场 (「水波」或雨丝/冰雹冲击)
bool shouldRun();

/// 每帧: 鼠标窗口像素(原点左上) + 是否在客户区/按下
void frame(float mouseX, float mouseY, bool inside, bool buttonDown, const Params& p);

/// 排队随机落点 (下一帧 frame() 写入高度场)
/// maskSlot: 采样/过滤用的曲线 mask; 默认水面
/// avoidObstacle: 无天空时避开障碍 mask (布料/静物/人脸/挂饰)
void injectRandomDrops(int count, float radiusPx, float strength,
                       fxcurvemask::Slot maskSlot = fxcurvemask::Slot::Ripple,
                       bool avoidObstacle = false);

/// 在指定 UV 坐标注入一个精确落点 (声场模式用)
/// u,v: 图片UV坐标 (0~1)
/// radiusPx: 落点半径(像素), strength: 落点强度
void injectDropAt(float u, float v, float radiusPx, float strength);

/// 带风向延迟的排队落点: 从风入口到风出口依次触发 (最多 maxDelaySec)
/// windDirU/windDirV: 风向在UV空间的单位向量 (右=+u, 下=+v)
void injectDelayedDrops(int count, float radiusPx, float strength,
                        float windDirU, float windDirV, float maxDelaySec,
                        fxcurvemask::Slot maskSlot = fxcurvemask::Slot::Ripple);

/// 软重置: 临时强制 damp 衰减以快速消散高度场（用于切歌等场景）
/// \param durationSec  持续时间（秒），超时后自动恢复
/// \param decayVfxD    衰减速度（vfxD 空间: 0=不衰减, 0.6=标准0.995, 1.5=最大0.92）
void requestSoftReset(float durationSec, float decayVfxD);

/// 立即清除水波高度场与待处理落点(用于进入图片编辑模式等场景):
/// 清零双高度场 RTV + 清空 pendingDrops + 取消进行中的软重置,
/// 使退出编辑模式时不残留波纹。需在 DX context 可用时调用(渲染循环内)。
void clearHeightField();

void shutdown();

} // namespace dx11ripples

// ============================================================================
// #1699R2 GL 鱼群水波折射采样包 — 与 applyRender/ps_render 完全同源的参数快照
// 鱼群(type6, mode4固定位置水下)在 GL 侧按同一高度场做折射变形。
// 高度场经 CPU 旁路传递 (双 staging 乒乓, 每 2 帧一次无 stall 回读):
//   RG32F 不在 D3D11 legacy SHARED 格式白名单 → interop 注册不可行;
//   256²×8B=512KB/次上传对 PCIe 可忽略; 水波慢变化, 30Hz 回读视觉无感。
// ============================================================================
namespace dx11ripples {

struct RippleRefract {
    bool active = false;            // 高度场CPU快照就绪
    int res = 256;                  // 高度场分辨率 (正方形)
    const float* heightCpu = nullptr; // [res*res*2] RG交错(r=height), 乒乓快照(本帧GL用完后下帧失效)
    uint32_t cpuVersion = 0;        // CPU快照版本号 (GL侧据此判断是否重新上传)
    // ImageXform: 背板px(左上原点,y向下) → 图片UV (ps_render pixelToImageUV 同源)
    float cx = 0, cy = 0, dw = 1, dh = 1, cosR = 1, sinR = 0;
    float perspective = 1.0f;       // 0=俯视圆波 1=全图透视 (上弱下强)
    float perturbance = 0.03f;      // 折射位移强度
    // #1652 风生微波 (windRippleOffset 同源参数)
    float windDirX = 0, windDirY = 0, windAmp = 0, turbAmp = 0;
    float windPhase = 0, turbPhase = 0, gustAmp = 0;
    int scrW = 0, scrH = 0;         // DX背板尺寸 (粒子FBO可能aq降档, GL侧按比例换算)
};

/// 取最近一次的折射参数快照 (GL 鱼群折射用; 高度场未回读时 heightCpu=null)
RippleRefract getRippleRefract();

/// R3d性能修复: 高度场CPU快照门控 — 仅场景存在活跃鱼群(type6)emitter时开启。
/// 旁路的 Map(staging) 是每帧 D3D11 CPU↔GPU 同步点, 无鱼场景(大多数)纯白付
/// pipelining 代价 → 默认关, 由 main_dx11 粒子帧按需开关。
void setHeightSnapshotEnabled(bool en);

} // namespace dx11ripples

#endif
