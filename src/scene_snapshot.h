#pragma once

#include <d3d11.h>

// ============================================================================
// 统一场景快照服务 (#2563 优化②: 共享场景快照 + 区域化拷贝)
// 单张全屏快照替代 sky/ocean/ripples/sway/ornament/particle-lightScene
// 各自持有的独立 s_sceneTex 全屏 CopyResource — 帧内多次消费共享同一 SRV;
// 写主 RT 的 pass 按区域 dirty 增量同步 (CopySubresourceRegion), 无有效
// 区域时退化为全屏同步 (srv() 时 CopyResource)。
//
// 状态机:
//   STALE  快照内容过期 → srv() 时全屏 CopyResource 重建 → SYNCED
//   SYNCED 快照 == 主 RT 当前内容 → srv() 零拷贝; dirty(box) 立即区域
//          拷贝保持同步, 后续消费者零拷贝复用
//
// 协议 (全部渲染线程内调用, 无锁):
//   - 帧边界: dx11BeginFrame() 每帧调 dirtyAll() (基底重绘必然全变)
//   - pass 写主 RT 后: dirty({x0,y0,x1,y1}) 声明变化区域; 写域未知或
//     全屏时 dirtyAll()。漏标 = 后续消费者读到旧内容 → 各写点必须遵守
//     (sky 光照/合成、ripples applyRender/blitDispFrame、粒子 overlay、
//      resolveLight、ocean、sway、ornament — 见各模块改造注释)
//   - 消费: srv() = "主 RT 当前内容"; srvRegion(box) = 无条件区域拷贝
//     (跳帧节流模块的区域化消费, 语义同原 ripples captureScene(box):
//     仅该区域可靠, PS 对区域外不消费)
//   - box 格式: {x0, y0, x1, y1} 主 RT 像素坐标 (左闭右开), 内部自动
//     clamp 到 RT; box==nullptr ≡ 全屏
//   - 源: g_dx11.sceneTex 优先, 回退 swapchain backbuffer (与各模块原
//     captureScene 的选择逻辑一致)
//
// 漏标探测 (#2569): 手写协议的漏标 = 消费者静默读到旧内容(残影/滞后一帧,
// 静态截图验收测不出)。所有"写主 RT"的公共绘制入口调用 dbgNoteMainRtWrite
// 计数, dirty/dirtyAll 计声明; 消费(srv/srvRegion)时 writes>declares 即
// dbgPrint 警告 — 把静默错变成可见信号。帧末安全区写点(holdBlit/flipH/
// WARP UI直绘主RT)只 note 不 dirty: 其后无消费者, 下帧 dirtyAll 兜底。
// ============================================================================
namespace scenesnap {

// 主 RT 内容变化声明: box 区域变化 (SYNCED 时立即 CopySubresourceRegion
// 保持同步; STALE 时无操作 — 下次 srv() 全屏刷新自然覆盖)。
// box=nullptr ≡ dirtyAll()。
void dirty(const int* box /* {x0,y0,x1,y1} 或 nullptr */);
void dirtyAll();

// (#2569) 漏标探测: "写主 RT 的绘制"发生后调用(渲染线程, 零成本计数)。
// tag = 写点标识(诊断日志定位用)。覆盖边界: 公共绘制入口与帧末出口
// (texrect/cursor/holdBlit/flipH/UI主RT); 特效模块内部 drawQuad 到主 RT
// 由各自紧随的 dirty() 保障, 不需 note。
void dbgNoteMainRtWrite(const char* tag);

// (#2948 临时诊断) FCC_ALPHA_PROBE=1: 抽样纹理 alpha 统计打日志。
bool dbgProbeEnabled();
void dbgProbeRes(ID3D11Resource* res, const char* site);

// (#2804) 取自上次调用以来的 dirty 声明域 (帧内特效污染域追踪, 供 img3d
// pfx 回放帧按域恢复快照 — 替代整 imgBox 重拷)。返回矩形数; 每矩形
// {x0,y0,x1,y1}; 出现过 dirtyAll 时返回 1 个全屏矩形 {0,0,-1,-1}。
// 取出后清空 (单消费者: 主循环 img3d 段每帧一次)。
int takeRecentDirty(int out[][4], int cap);

// 取主 RT 当前内容的共享快照 SRV; STALE 时全屏 CopyResource → SYNCED。
// 返回 nullptr: device/主 RT 不可用 (极早期), 调用方自行回退。
// 拷贝 src=主 RT (绑 RTV 状态下 CopyResource 沿各模块既有实践)。
ID3D11ShaderResourceView* srv();

// 无条件区域拷贝并返回 SRV (不改变 STALE/SYNCED 判定: STALE 下拷完仍
// 只有该区域可靠, 下次 srv() 仍会全屏刷新; SYNCED 下内容与全屏一致)。
ID3D11ShaderResourceView* srvRegion(const int* box /* {x0,y0,x1,y1} */);

// 设备丢失/关停: 释放快照纹理 (不持有主 RT 引用)。
void release();

} // namespace scenesnap
