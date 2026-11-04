// ============================================================================
// GBuffer-lite: 运动矢量 + 最小深度缓冲 (S3 #2565)
// ============================================================================
// 动机: 主 FXAA 已移除(#2190)、无 TAA/运动矢量/深度输入; DLSS 插件以 DLAA
// 模式运行但 MV 恒为零(静态时域累积无重投影依据); AMD/Intel 用户仅粒子域
// FXAA; 主链无深度缓冲 → 无 early-Z/SSAO/DoF 基础。
//
// 协议:
//   MV    RG16F 全屏, 语义 = 像素单位 curPos - prevPos (输出分辨率像素;
//         0 = 静态/背景, DLSS 对零 MV 按静止像素时域累积, 天然正确)。
//   Depth R32F 全屏, 语义 = 线性深度 [0,1] 近 0 远 1 (far=1600m, 与海洋
//         vs_ocean_grid 的 sat(d3/1600) 一致; 天空/无写区 = 1.0 清零值)。
//         注: DLSS 官方期望非线性硬件深度, 线性深度实测被接受(单调一致),
//         风险与备选(切非线性)见事务 report。
//
// 生命周期:
//   activate()   消费者出现 (dx11RegisterUpscaler 非空 / FCC_GBLITE=1)
//   frameBegin() dx11BeginFrame 内: 活跃则 ensure + 清零 (MV=0, Depth=1)
//   deactivate() 消费者注销: 延迟 kReleaseDelayFrames 帧后真正 Release
//                (RPC 开关抖动防抖; 期间纹理保内容但不清零)
//   query()      v42 gbuffer_query 桥 (渲染线程, DLSS upscaleCb 内调用)
//
// 生产者 (各自 shader 带 FCC_MV 编译期宏分支, 未启用零指令增量):
//   海洋 grid / sway / 粒子(域映射) / 布料 PBD — 详见各模块 /*[S3#2565]*/ 锚。
//
// 线程: 全部渲染线程 (与 scenesnap 相同纪律), 无锁。
// ============================================================================
#pragma once

#include <d3d11.h>

namespace gblite {

// 消费者声明: upscaler 注册 (fn!=null) 或注销 (fn==null)。
// 建议经 dx11RegisterUpscaler 自动驱动, 插件无需直呼。
void activate();
void deactivate();

// 本帧是否应生产 (生产者每帧查询, false = 完全旁路零开销)
bool active();

// 帧边界 (dx11BeginFrame 调): 活跃时 ensure 纹理并清零。
// 静态图 + 无消费者: 纹理不分配, 本函数 O(1) 早退。
void frameBegin();

// RTV 访问 (生产者 MRT 绑定用; nullptr = 未分配/未活跃)
ID3D11RenderTargetView* mvRtv();
ID3D11RenderTargetView* depthRtv();

// v42 gbuffer_query 桥: outMvTex/outDepthTex 返回 ID3D11Texture2D* (引用
// 归本模块, 调用方不 Release)。返回 false = 本帧无有效 GBuffer。
bool query(void** outMvTex, void** outDepthTex, int* outW, int* outH);

// 尺寸变化 (dx11UpscalerNotifyReset 路径) / 设备关停
void onResize();
void release();

// RPC 诊断 json (调用方 free)
char* statusJson();

} // namespace gblite
