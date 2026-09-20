// ============================================================================
// shader_manager — shader 源码外部化 + 运行期热重载 (#1632)
//
// 职责:
//   1. 定位 shader 根目录 (搜索顺序):
//        <exe>\shaders                       — 安装目录 / POST_BUILD 复制产物
//        <exe>\..\..\res\shaders             — 开发树直接运行 (build\Release\..\..)
//        res\shaders                         — cwd 相对 (工具/CLI 场景)
//   2. getSource(relPath, group): 返回文件内容 (NUL 结尾, 缓存于内存)。
//      首次调用读盘并缓存; 文件不存在 → nullptr + 错误日志 (无内置 fallback,
//      缺目录属部署错误必须暴露)。
//   3. 热重载: 主线程每帧 pollHotReload() (内部节流 500ms)。对已加载文件
//      stat 比对 mtime+size → 变化后重读, 内容确有差异才 bump 版本并标记
//      所属组 dirty → 在锁外回调组的 rebuild 函数 (由各渲染子系统重建
//      GPU 对象; 重建失败保留旧对象)。
//   4. 编译缓存联动: dx11CompileShader (FNV-1a 内容寻址) 与
//      glShaderCache::buildProgram (SHA-1 源码寻址) 天然按源码内容失效,
//      新源码 → 新 hash → 自动重编, 无需任何额外失效逻辑。
//
// 线程模型:
//   - getSource 可在任意线程调用 (粒子系统 GL 异步初始化线程) → 内部互斥锁
//   - pollHotReload / registerGroup 必须主线程 (rebuild 回调里做 GL/DX 操作)
// ============================================================================
#pragma once

#include <string>
#include <vector>

namespace shaderMgr {

/// 定位 shader 根目录 (幂等)。进程内首次 getSource/poll 时自动调用。
void init();

/// 获取 shader 源码。relPath 形如 "particle/cs_physics.glsl" (res/shaders 下相对路径,
/// 统一使用 '/')。group = 逻辑组名 (热重载粒度, 如 "render"/"particles")。
/// 返回 NUL 结尾内容指针 (缓存生命周期=进程; 内容变更后旧指针失效, 调用方
/// 每次编译前重新调用), 失败返回 nullptr。
const char* getSource(const char* relPath, const char* group);

/// 注册热重载组。rebuild 在主线程、互斥锁外被调用; 内部应重新 getSource
/// 并重建 GPU 对象, 失败时保留旧对象。重复注册按名字幂等 (后注册覆盖)。
using RebuildFn = void (*)(void* userdata);
void registerGroup(const char* name, RebuildFn fn, void* userdata);

/// 主线程每帧调用 (内部节流)。检测到内容变化后逐组回调 rebuild。
void pollHotReload();

/// #8857(风主)资源热重载中心: 事件式轮询 — 去抖(变化后0.5s静默窗口, 编辑器
/// 多次写盘合并)+冷却(触发后10s内不重复触发, 期间新变化保持dirty到期补跑)。
/// 由热重载watcher线程调用(不执行组回调 — 由调用方后台重建)。
/// 返回1=事件就绪: changedRelPaths=本轮内容实际变化的文件(relPath);
/// groups=需重建的组名(注入变化=仅"particles", relPaths为空)。
/// 与pollHotReload共用检测状态, 二者不可同时驱动(迁移后仅watcher调用)。
int pollEvents(std::vector<std::string>& changedRelPaths,
               std::vector<std::string>& groups);

/// #1958(风主"Ctrl+L强制扫描"): 强制版 pollEvents — 先 detectLocked 立即
/// 检出最新盘上状态(mtime/size), 再绕过静默窗/冷却直接收集派发。供用户
/// 显式触发(Ctrl+L), watcher 线程调用; 常规 pollEvents 状态(节流戳等)
/// 不受影响。返回1=有组需重建。
int forcePoll(std::vector<std::string>& changedRelPaths,
              std::vector<std::string>& groups);

/// #8857: 线程安全源码拷贝 — 后台编译线程用。getSource 返回的指针在并发
/// 热重载(std::move重载entry内容)时可能悬挂; 本接口在锁内复制, 编译期间
/// 无生命周期问题。失败(文件缺失)返回 false。
bool getSourceCopy(const char* relPath, const char* group, std::string& out);

/// 全局内容版本: 每次任一文件内容实际变化 +1。子系统可用它做代数比对
/// (如 dx11_ripples 的 shaderGen)。
unsigned version();

/// 诊断: 本进程触发热重载的次数。
int reloadCount();

// ----------------------------------------------------------------------------
// #1822: Lua 运行时 Shader 注入 (通用能力, 任意脚本/类型可用)
//
// 机制: shader 源文件中放置标记行 (整行), 形如:
//     // @LUA_INJECT:hookName
// getSource 返回前, 该标记行整行被替换为注册的注入代码 (hook 未注册则
// 保留原标记行=无害注释)。拼接结果缓存在 entry (签名 = 注入代数+内容代数,
// 文件热重载/注入更新任一变化均重新拼接)。
//
// 生效链: setLuaInject 保存代码 → 相关 entry 标 injectDirty → 主线程
// pollHotReload (≤500ms) 收集组回调 rebuild → 子系统重新编译 (内容寻址
// 缓存按拼接后源码自动重编; 编译失败由子系统兜底保留旧 program)。
//
// 线程: setLuaInject 任意线程 (内部互斥); 重建仍走主线程 pollHotReload。
///
/// 注册/更新注入代码。code=nullptr 或空串 = 清除该 hook (恢复标记行)。
/// owner (#8884): 属主id — 同一hook多脚本并存(papers/鱼缸各自槽位, 按
/// owner名字典序拼接; 各注入体自身按type守卫作用域); 缺省""=legacy单槽。
/// 返回注入代数 (每次实际变化 +1)。
unsigned setLuaInject(const char* hook, const char* code,
                      const char* owner = "");

/// 查询已注册 hook 列表 (含代码长度)。out 形如 {"hook": {"len": N}, ...}。
/// 供诊断/RPC 状态回报。
const char* getLuaInjectsJson();

/// #1822: 当前注入代数 (setLuaInject 每次实际变化 +1)。
/// 子系统 init 可快照比对: init 完成后 gen 已前进 → 说明 init 编译未含
/// 最新注入 (lua 提交晚于 getSource 首调) → 主动 reload 一次补上 —
/// 修复"启动早期注入提交被 reloadPrograms(!initialized) 静默丢弃且无重试"
/// 的安装版彩纸屑随机色失效问题。
unsigned injectGen();

/// #1939(R4) base-first: 抑制期 getSource 按无注入拼接 — 基础版程序指纹
/// 恒定(不随 lua 注入内容变), 驱动 GLCache 恒热, initParticleUI 秒建;
/// init 完成后 setInjectSuppressed(false) + forceInjectRebuild() 由热重载
/// 后台线程补编译注入版并 adopt 无缝换装(lua 注入冷编译 5~10s/程序
/// 不再挡出鱼关键路径)。内部状态切换自增注入代数(拼接缓存签名失效)。
void setInjectSuppressed(bool suppressed);

/// #1939(R4): 标记所有含注入标记行的 entry injectDirty + 注入代数+1 —
/// 下一轮 watcher 派发 particles 组后台重建(未注册任何 hook 时零动作)。
void forceInjectRebuild();

/// #1822(风主"随机色回归"根治): injectDirty 延迟消费 — 组重建回调在
/// reloadPrograms 实际执行后调用; 仅当自投递(快照 gen)以来无新注入提交时
/// 才清除各 entry 的 injectDirty。早退(pwMode 未就绪窗口等)不调用 →
/// dirty 保留 → pollHotReload 下轮重试, 根治"启动窗口期注入被回调早退
/// 静默吞掉(先清 dirty 后回调)且内容相同提交不再置 dirty = 永久死局"。
void clearInjectDirtyIfUnchanged(unsigned gen);

/// #8884: 组重标脏 — 派发被放弃路径(启动静默期/在飞跳过)的文件dirty补偿
/// (collectLocked消费dirty后才放弃会丢失重载; 重标后下轮重新收集派发,
/// 内容寻址签名保证未变时重建零成本)。返回标记entry数。
int markGroupDirty(const char* group);

/// #1878: 预应用注入 snippet — 扫描 <root>/particle/inject/*.glsl, 按文件名
/// (去扩展名=hook名) 逐个 setLuaInject(内容原样字节, 不做任何变换)。
/// 供 --gen-shader-cache / --gen-gl-shader-cache 预热: 运行时 papers.lua
/// 从同批文件读取并经 rpc set_inject 提交完全相同的代码串 → getSource 拼接
/// 结果字节一致 → GL 缓存 SHA-1 键一致 → 安装后首跑命中预编译缓存
/// (根治"安装后首次运行粒子特效延迟数秒现场编译")。
/// 返回成功注册的注入条数 (root 缺失返回 -1; 空文件跳过不注册)。
int loadInjectSnippets();

} // namespace shaderMgr
