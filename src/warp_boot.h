#pragma once
// ============================================================================
// (#2345) WARP 首图先行呈现
// 真GPU(如NVIDIA)机上 D3D11CreateDevice 驱动 per-process 初始化恒 ~530ms
// (GPU锁等待0, flags/FL/adapter参数无关 — 驱动固有成本, #2233/#2345实测),
// 是0.5s出图目标的绝对瓶颈。本模块两阶段先行呈现:
//   1. prepareAsyncKick: 后台线程 解码首图→建WARP设备+合成交换链→CPU合成
//      (firstFit几何+预乘BGRA)→**随后才kick NV设备创建**(进程内并发D3D设备
//      创建实测互相阻塞~1s, 必须WARP先建好NV后发起 — 串行发起, 与主链并行)。
//   2. presentWithHwnd: 主线程窗口创建后调用 — DComp target+visual+Present+
//      Commit 上屏(用户~0.2s看到图)。
//   NV设备就绪后 dx11Init 复用本模块的 DComp 设备+target(visual内容原子
//   切换到NV交换链=无缝), 随后 teardown 拆卸WARP资源。
//
// 呈现几何与 viewer 首帧 firstFit(calcBaseSize) 一致: 原尺寸100%(可入屏)/
// 全屏适应 缩放居中, 矩形外全透明(alpha=0)。阴影/特效由NV接管帧补齐。
// ============================================================================
#include <windows.h>

namespace warpboot {

/// 阶段1(后台): 解码+WARP设备/交换链+CPU合成; 完成后内部kick NV设备创建
/// (dx11CreateDeviceAsync — WARP设备必须先建好, 见头注)。幂等(仅首次生效)。
/// gen离线模式/无路径/嵌入模式由调用方把关不调用。
void prepareAsyncKick(const char* imgPathUtf8, int fbW, int fbH,
                      int screenW, int screenH);

/// 阶段2(主线程, 窗口创建后): WARP首图上屏(DComp)。
/// 成功=true: 持有窗口DComp target供dx11Init接管。合成未就绪/失败=false。
bool presentWithHwnd(HWND hwnd);

/// 是否持有(呈现中)先行状态 — dx11Init的DComp段优先接管。
bool holdsPresentation();

/// 移交 DComp 设备+target 所有权给 dx11Init(移出后本模块不再释放它们;
/// visual/交换链/WARP设备仍由本模块持有, teardown 释放)。
void handoffComposition(void** outDcompDevice, void** outDcompTarget);

/// (#2345无缝接管) NV首帧present完成后调用 — DComp root原子切换到NV
/// visual(同DWM合成周期, WARP图被同几何NV帧直接替换=零闪烁), 随后
/// teardown WARP资源。幂等; 非先行状态零开销。
void switchRootAndTeardown(void* nvVisual);

/// 拆卸先行呈现资源(visual先被dx11Init的SetRoot原子换下;
/// WARP交换链/设备随后释放)。幂等。
void teardown();

/// 先行首图是否成功呈现过(诊断/日志用)
bool everPresented();

}  // namespace warpboot
