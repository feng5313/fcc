#pragma once
#include <mutex>
// ============================================================================
// 安装期全量暖机链(#2203) — 所有 cache / shader 编译 / 驱动 JIT 在安装阶段
// 完成(风主令#10255): 无窗口 D3D11 设备 + 编译暖机钩子(每条目建对象即驱动
// DXBC→ISA JIT, 机器级驱动缓存落盘) + lua插件装载/注入收敛泵 + atlas/perlin/
// mesh 数据落盘 + last-good(LKG)快照推进。gen 进程无窗口运行, 调用方随后
// fccGracefulExitNow(ExitProcess → DLL_PROCESS_DETACH 期驱动缓存落盘)。
// 供 --gen-shader-cache / --gen-gl-shader-cache 调用(安装器 /S、build.bat
// install_prewarm、开发树 fcc_runtime_cache stamp gen)。
// ============================================================================
#ifdef FCC_USE_DX11
namespace genwarm {

// 装载段: settingsInit(fcc.json 扩展开关/localDirs, 装载集与运行期一致) →
// shaderMgr::init → 粒子 owner 路由(job 队列, 本线程=owner) → 插件装载(mpv
// off, 等扫描) → 无窗口设备 + 打开编译暖机钩子。
// 返回: 0=设备就绪(全链可跑) | 2=无 GPU/设备失败(仅纯编译, 现状行为)。
int setup(int argc, char** argv);

// 粒子域段: base-first 抑制期 init(设备上建 GPU 对象=驱动 JIT 自然发生) →
// 帧驱动 + 懒加载 ensure → registerGroup + 解除抑制 + forceInjectRebuild →
// 静默收敛泵(lua 启动脚本完成 + 注入代数稳定) → 法线槽泵 → 终局收敛 →
// atlas/perlin/mesh cache 落盘(=运行期 init 读取路径, 首跑零生成) →
// LKG 快照推进(仅全程无错)。
// 返回: 0=完成 | 2=容错(无设备/粒子 init 失败, 运行期按需现编) | 3=编译错误。
int particleChain();

// 收尾: plugins().unload()(停 lua worker, 之后关闭期无在途 rpc) → 粒子子系统
// 释放(需设备, 先于设备释放) → 关暖机钩子 → 释放设备。
void finish();

// (#2219) gen 进度上报: 输出 "GENPROG <frac> <stage> [n m]" 行到 stdout。
// 安装器经重定向日志轮询解析; frac∈[0,1] 单调不回退; n/m=可选条目计数。
// stage 为 ASCII id, 安装器侧 genStageDetail 映射为本地化文案(两处同步维护)。
void genProgress(double frac, const char* stage, int n = -1, int m = -1);

// (#2494) gen 诊断行输出互斥 — GENPROG(本文件 genProgress)与 GENFILE
// (main_dx11 genCompileNotify)共用: 并行编译线程的 GENFILE 与泵/主线程的
// GENPROG 并发 cliPrint 会行间撕裂(实测 timing 记录出现残缺 stage 名
// "set"/"setu" — 安装器解析被撕裂行后耗时数据污染)。
std::mutex& printMx();

}  // namespace genwarm
#endif
