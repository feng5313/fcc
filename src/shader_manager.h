// ============================================================================
// shader_manager — shader 源码外部化 + 运行期热重载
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
#include <set>
#include <vector>

namespace shaderMgr {

/// 定位 shader 根目录 (幂等)。进程内首次 getSource/poll 时自动调用。
void init();

/// 设置粒子类型模块激活集 (#10646 编译时间优化)。names 为
/// hlsl/particle/type/ 目录下模块文件名集合 (如 {"fs_insect.hlsl"});
/// 激活集非空时, 未命中的 type/ #include 不展开 → 粒子 shader 编译量
/// 从全类型降到场景实际类型。空集 = 全包含 (gen 预热/开发默认)。
/// 集合变化后, 后续 getSource 按需重展开 (内容寻址缓存自动区分);
/// 调用方需自行触发粒子组重建。
void setActiveTypeFiles(const std::set<std::string>& names);

/// (#2349→#2595更新) 激活集查询 — 用途: ①type/模块源码展开过滤(见上,
/// 编译量优化) ②物理9单元链species dispatch判定(particle侧查
/// cs_emit_fish/bird.hlsl  membership; species编译期宏已随#2595退役):
/// empty()=空集(全展开语义); contains(base)=模块文件名(如
/// "cs_emit_fish.hlsl")在当前激活集。线程安全(内部锁)。
bool activeTypeFilesEmpty();
bool activeTypeFilesContains(const char* base);

/// 获取 shader 源码。relPath 形如 "glsl/particle/cs_physics.glsl"
/// (AAA架构: 顶层按 RHI 分层 glsl/|hlsl/, 二级按功能域, 相对
/// res/shaders 且统一使用 '/')。group = 逻辑组名 (热重载粒度, 如
/// "render"/"particles")。
/// 返回 NUL 结尾内容指针 (缓存生命周期=进程; 内容变更后旧指针失效, 调用方
/// 每次编译前重新调用), 失败返回 nullptr。
const char* getSource(const char* relPath, const char* group);

/// 注册热重载组。rebuild 在主线程、互斥锁外被调用; 内部应重新 getSource
/// 并重建 GPU 对象, 失败时保留旧对象。重复注册按名字幂等 (后注册覆盖)。
using RebuildFn = void (*)(void* userdata);
void registerGroup(const char* name, RebuildFn fn, void* userdata);

/// 主线程每帧调用 (内部节流)。检测到内容变化后逐组回调 rebuild。
void pollHotReload();

/// 资源热重载中心: 事件式轮询 — 去抖(变化后0.5s静默窗口, 编辑器
/// 多次写盘合并)+冷却(触发后10s内不重复触发, 期间新变化保持dirty到期补跑)。
/// 由热重载watcher线程调用(不执行组回调 — 由调用方后台重建)。
/// 返回1=事件就绪: changedRelPaths=本轮内容实际变化的文件(relPath);
/// groups=需重建的组名(注入变化=仅"particles", relPaths为空)。
/// 与pollHotReload共用检测状态, 二者不可同时驱动(仅watcher调用)。
int pollEvents(std::vector<std::string>& changedRelPaths,
               std::vector<std::string>& groups);

/// 强制版 pollEvents (Ctrl+L强制扫描) — 先 detectLocked 立即
/// 检出最新盘上状态(mtime/size), 再绕过静默窗/冷却直接收集派发。供用户
/// 显式触发(Ctrl+L), watcher 线程调用; 常规 pollEvents 状态(节流戳等)
/// 不受影响。返回1=有组需重建。
int forcePoll(std::vector<std::string>& changedRelPaths,
              std::vector<std::string>& groups);

/// 线程安全源码拷贝 — 后台编译线程用。getSource 返回的指针在并发
/// 热重载(std::move重载entry内容)时可能悬挂; 本接口在锁内复制, 编译期间
/// 无生命周期问题。失败(文件缺失)返回 false。
bool getSourceCopy(const char* relPath, const char* group, std::string& out);

/// base 形态源码拷贝 — 复制 entry 原文(展开#include, 不做
/// 注入拼接), 供 base 程序集预编译(gen/探测); group 缺省 particles,
/// 非粒子域调用(sweep)传实际子域组名防热重载组污染。
bool getSourceCopyBase(const char* relPath, std::string& out,
                       const char* group = "particles");

/// (#11678) 全量展开源码拷贝(注入拼接版) — 忽略当前激活集(particle/
/// type/ 模块全展开), 注入拼接语义与 getSourceCopy 完全一致(含
/// base-first 抑制期无注入)。运行期"激活集过滤版缓存 miss → 全量版
/// 缓存命中"变体回退用: gen 预热恒以空激活集编全量版, 过滤版键组合
/// 不可枚举而全量版恒在缓存 → 安装后首跑任意场景零现场编译。
/// 临时展开, 不污染 entry 缓存(当前激活集的缓存不受影响)。
bool getSourceCopyFull(const char* relPath, const char* group, std::string& out);

/// (#11678) 全量展开 base 形态拷贝 — getSourceCopyBase 的空激活集等价
/// (展开#include不拼注入); buildBaseProgramSet 的全量版回退用。
bool getSourceCopyBaseFull(const char* relPath, std::string& out);

/// 全局内容版本: 每次任一文件内容实际变化 +1。子系统可用它做代数比对
/// (如 dx11_ripples 的 shaderGen)。
unsigned version();

/// 诊断: 本进程触发热重载的次数。
int reloadCount();

// ----------------------------------------------------------------------------
// Lua 运行时 Shader 注入 (通用能力, 任意脚本/类型可用)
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
/// owner: 属主id — 同一hook多脚本并存(papers/鱼缸各自槽位, 按
/// owner名字典序拼接; 各注入体自身按type守卫作用域); 缺省""=legacy单槽。
/// 返回注入代数 (每次实际变化 +1)。
unsigned setLuaInject(const char* hook, const char* code,
                      const char* owner = "");

/// 查询已注册 hook 列表 (含代码长度)。out 形如 {"hook": {"len": N}, ...}。
/// 供诊断/RPC 状态回报。
const char* getLuaInjectsJson();

/// 已注册注入 hook 对应的实际文件相对路径(正斜杠, 形如
/// "glsl/particle/inject/<hook>.glsl")。供热重载提示显示注入文件名(#2103)。
/// 线程安全, 返回副本。
std::vector<std::string> getInjectFiles();

/// 当前注入代数 (setLuaInject 每次实际变化 +1)。
/// 子系统 init 可快照比对: init 完成后 gen 已前进 → 说明 init 编译未含
/// 最新注入 (lua 提交晚于 getSource 首调) → 主动 reload 一次补上。
unsigned injectGen();

/// base-first: 抑制期 getSource 按无注入拼接 — 基础版程序指纹
/// 恒定(不随 lua 注入内容变), 驱动 GLCache 恒热, initParticleUI 秒建;
/// init 完成后 setInjectSuppressed(false) + forceInjectRebuild() 由热重载
/// 后台线程补编译注入版并 adopt 无缝换装(lua 注入冷编译 5~10s/程序
/// 不再挡出鱼关键路径)。内部状态切换自增注入代数(拼接缓存签名失效)。
void setInjectSuppressed(bool suppressed);

/// 标记所有含注入标记行的 entry injectDirty + 注入代数+1 —
/// 下一轮 watcher 派发 particles 组后台重建(未注册任何 hook 时零动作)。
void forceInjectRebuild();

/// (#2613) 装载期注入批量屏障 — begin/end 配对(可嵌套), 包住"一批"
/// 注入注册(启动脚本装载/扩展包装载)。屏障期间 setLuaInject/
/// setInjectSuppressed/forceInjectRebuild 只改状态不推进代数不标dirty
/// (getSource 拼接用进入时冻结快照 → 编译管线不见半注册中间态源,
/// 杜绝键漂移导致的首跑现场冷编译); 最外层 endInjectBatch 一次性
/// 推进代数+全量标dirty, watcher 下轮以全部hook就绪终态重建(=gen
/// inject_full 预编译键, 磁盘HIT零编译)。任意线程, 内部互斥。
int  beginInjectBatch();
void endInjectBatch();

/// (#2613) 注入活动静止判据 — 存在未派发消费的 injectDirty 返回 true。
/// watcher 派发前组合 luaBusy 使用: lua 忙碌时顺延注入组派发, 等空闲
/// 以稳定注入集重建(防半注册中间态源进编译管线)。
bool hasPendingInjectActivity();

/// (#2613) 距最近一次注入活动的毫秒数(从未活动=恒静止)。watcher 派发
/// 注入重建前判 <3s 顺延 — 覆盖非 lua 通道(blockai RPC 等)的逐 hook
/// 注入序列(间隔秒级), 合并为一次终态重建。
double injectQuietForMs();

/// injectDirty 延迟消费 — 组重建回调在 reloadPrograms 实际执行后调用;
/// 仅当自投递(快照 gen)以来无新注入提交时才清除各 entry 的 injectDirty。
/// #9628: 成功清除时一并清 pendingGen<=gen 的 owner 待编译记录
/// (设置页"扩展着色器编译中"状态据此翻绿; keepDirty=编译失败保留重试)。
void clearInjectDirtyIfUnchanged(unsigned gen, bool keepDirty = false);

/// 记录注入提交者脚本路径(#9628: 扩展着色器编译状态归属; owner→_caller,
/// lua 宿主注入; 空caller忽略)。仅诊断/状态展示用, 不影响编译链。
void setInjectOwnerCaller(const char* owner, const char* caller);

/// (#2547) 无对账全清 injectDirty(+ownerPendingGen/inflight) — particles组
/// 启动静默期跳过派发专用(防 injectDirty 持留驱动冷却节奏无限重派刷日志);
/// 首帧就绪事件重派, sig比对保证内容语义不丢。
void clearInjectDirtyAll();

/// 组重标脏 — 派发被放弃路径(启动静默期/在飞跳过)的文件dirty补偿
/// (collectLocked消费dirty后才放弃会丢失重载; 重标后下轮重新收集派发,
/// 内容寻址签名保证未变时重建零成本)。返回标记entry数。
int markGroupDirty(const char* group);

/// shader根目录(正斜杠UTF-8; 未定位返回空串)。
/// 供热重载中心做扫描级目录树快照。线程安全。
std::string rootDir();

/// 指定relPath列表标脏(变更+新增重试入口) —
/// 匹配entry本体或任一entry的include依赖(依赖文件非entry本体也能触发
/// 其组重建)。未加载/未匹配路径忽略(无重载语义)。watcher线程可调。
/// 返回标记的entry数。
int markPathsDirty(const std::vector<std::string>& relPaths);

/// 组内已加载源文件清单(relPath, map键序=字典序) — 数据驱动热重载
/// (#2421): "当前被使用的shader决定跟踪范围"(getSource/getSourceCopy
/// 登记即纳入, #include依赖经宿主展开内容反映)。仅含成功读盘的entry。
/// 线程安全。取代各子系统硬编码重建清单(漏新增shader=热重载盲区)。
std::vector<std::string> groupSourcePaths(const char* group);

/// 预应用注入 snippet — 扫描 <root>/particle/inject/ 顶层 *.hlsl
/// (通用机制; 当前仓库顶层无内置snippet — #2549 papers三段注入已原生
/// 内联进宿主shader), 按文件名(去扩展名=hook名)逐个 setLuaInject(内容
/// 原样字节; 物理+fpk VFS双扫描)。子目录不扫(#11678裁定: inject/fish/*
/// 等子目录=扩展的bake模板, 扩展运行期以lua数据bake后按自身owner提交,
/// 引擎侧无法复现; baked注入的预编由插件装载链覆盖 — gen与运行期同序
/// 装载插件→扩展提交→收敛泵/无GPU分支按当时注入态编译=同键)。
/// 供 --gen-shader-cache / --gen-gl-shader-cache 预热。
/// 返回成功注册的注入条数 (root 缺失返回 -1; 空文件跳过不注册)。
int loadInjectSnippets();

// ----------------------------------------------------------------------------
// last-good 源码快照 — 改粒子 shader 后启动显示仍 ≤2 秒。
//
// 背景: 改粒子 shader 后新源码在驱动 GLCache 无命中 → 冷编译(大文件
// 可达十几秒)卡在 initParticleUI 关键路径; 稳态(缓存热)显示仅 ~1.1s。
//
// 机制(与 base-first 同哲学, 推广到文件级):
//   1. 不变式: **快照内容 = 最后一次成功完成 base init 的源码集**(启动
//      init以抑制注入的base形态编译) → serve 快照时 init 的 base 编译在
//      驱动 GLCache 必然命中 → 秒级显示。因此快照唯一推进点 =
//      ParticleSystem::init 成功(此刻构建所用源码); adoptReloadProgs 成功
//      **不**推进(adopt构建注入版变体, 该源码的base变体可能从未编译,
//      推进=下次启动base冷编译)。整集原子换目录写盘
//      (防半新半旧混合集的 SSBO 布局错配)。
//   2. 启动期 initParticleUI 前 serveLastGood(true): particle/ 下源码与快照
//      不一致时, getSource/getSourceCopy 返回**快照内容**; entry 记
//      servedStale。无快照/无差异=正常路径零动作。
//   3. init 成功后 serveLastGood(false): 恢复真实源码并标 dirty(静默语义:
//      成功不toast — 该重建在内容收敛前每次启动都会发生) → 既有热重载
//      管线(watcher→bg GL线程→buildReloadProgs→adoptReloadProgs)后台冷编
//      新版 + 无缝换装(失败保留旧程序+报错)。新版内容直到经历一次 base
//      init(如 --gen-shader-cache 或 快照文件缺失自愈) 才并入快照。
//   4. init 失败分支同样 disengage → pump 重试用真实源码重init(自愈)。
// ----------------------------------------------------------------------------

/// 落盘/推进 last-good 快照: 把当前已加载的 particle/ 源码(entry.content,
/// 含#include展开结果)整集原子写入快照目录。内容与现存快照一致时零写入
/// (常规启动不产生IO)。servedStale 的 entry 跳过(快照服役中=即快照内容)。
/// 仅应在 ParticleSystem::init 成功后调用(见上方不变式)。
/// 返回快照覆盖的文件数(0=无可快照内容/无变化)。
int snapshotLastGood();

/// 启动期快照服役开关。
///   on=true : 之后加载(及已加载)的 particle/ 源码改用快照内容(仅当快照
///             存在且**展开后内容**不同 — 与编译所见同构, #include不误报)。
///             返回已加载且被覆盖的文件数(启动首调通常0; 实际变更数看off)。
///   on=false: 恢复真实源码(重读盘), 内容确有差异的 entry 标 dirty(静默
///             派发语义) → 下一轮 pollEvents 收组派发热重载; 返回内容确
///             有差异的文件数(精确, 供日志/诊断)。
/// 任意线程可调(内部互斥; 粒子 worker 线程典型)。
int serveLastGood(bool on);

} // namespace shaderMgr
