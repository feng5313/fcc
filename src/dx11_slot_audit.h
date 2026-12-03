#pragma once
#include <cstddef>
#include <string>

// ============================================================================
// (#2948) 着色器槽位审计 — "绑定状态泄漏"类问题的自动检测与报错
// ----------------------------------------------------------------------------
// D3D11 immediate context 的绑定是粘性的: 某趟绑到 VS b1 的 CB 会一直留在那里,
// 直到被覆盖。若另一趟的 shader 声明了 b1 却不绑定(条件绑定/忘记绑定), 就会读到
// 上一趟遗留的 buffer —— #2948 实锤: 粒子 Mesh 趟把 ParticleMeshVSParams(5920B,
// float 开头)留在 VS b1, vs.hlsl 把它当 DeformCB(g_DeformEnabled=0.7的位≠0,
// g_VertexCount=巨大) → 底图顶点全崩 → sceneTex 无人写 → 全窗半透明。
//
// 两道防线:
//   1) 架构屏障(dx11BeginFrame): 每帧把 VS/PS 的 b/t/s 全部置 null —— "未绑=读0"
//      成为可预期语义, 跨帧遗留从架构上归零; 每个 pass 必须自绑其用到的槽位。
//   2) 本审计: D3DReflect 登记每个 shader 声明的 b/t/s 槽位与 CB 声明尺寸, draw
//      前核对当前绑定 —— CB未绑/过小(越界读)/过大(疑似他趟遗留; 但绑定尺寸
//      ==同名 cbuffer 任一登记声明尺寸时为合法"部分声明共享完整版CB", 豁免降
//      LOGI 不弹 toast) → LOGW + UI可见 toast; SRV/Sampler未绑 → LOGI(条件
//      资源合法, 只提示一次)。
//
// 用法: shader 创建成功后 registerShader(ptr, blob, len); draw 前 audit("tag")。
//       每个站点首次核对会打一条 "站点 <tag> 首次核对 ..." 日志(覆盖证据)。
// 关闭: 环境变量 FCC_SLOT_AUDIT=0 (默认开; 只在显式调用 audit 的站点生效,
//       开销 = 按声明槽位范围几次 Get* + 位图比对, µs级)。
// 自测: renderMesh 侧 FCC_SLOT_SABOTAGE=1 故意把别的 CB 留在 VS b1(复现 #2948
//       缺陷形态), 本审计必须当场 ✗ 报错并弹 toast — 检测有效性的回归开关。
// 线程: 登记/审计均在渲染线程; takePendingWarning 供主线程 UI 消费(内部加锁)。
// ============================================================================
namespace dx11slot {

// bytecode = CreateVertexShader/CreatePixelShader/CreateComputeShader 所用 blob
void registerShader(const void* shader, const void* bytecode, size_t len);

// shader 释放时调用(防指针复用产生错误期望; 可省略, 重复 register 会覆盖)
void unregisterShader(const void* shader);

// 校验"当前绑定的 VS/PS"是否满足各自 shader 反射出的槽位要求; 未登记的 shader 跳过
void audit(const char* site);

bool enabled();

// 取走待显示的 CB 违规摘要(每次违规只投递一次, 全程限量)。true=有新内容
bool takePendingWarning(std::string& out);

} // namespace dx11slot
