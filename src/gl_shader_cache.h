// ============================================================================
// gl_shader_cache — GL program 二进制缓存
//
// 持久化已编译/链接好的 GL program 二进制 (glGetProgramBinary / glProgramBinary),
// 后续启动命中 cache 时跳过 glCompileShader + glLinkProgram, 显著降低粒子
// 系统等首次 program 创建耗时 (典型从 ~10ms/program → <1ms/program)。
//
// 缓存键: driver vendor + renderer + GLSL 源码 SHA1 → 唯一文件名
// 缓存目录: 与 DX11 shader cache 同目录 (exe 旁 .cache\shader_cache\gl\), 启动期一次性确定
//
// 驱动若不支持 GL_ARB_get_program_binary, 自动回退到运行时编译 (无 cache)。
// ============================================================================
#pragma once

#include <cstdint>
#include <string>

namespace glShaderCache {

/// 初始化: 探测当前 GL context 是否支持 program binary, 并确定缓存目录。
/// 必须在持有 GL context 的线程调用 (通常在第一次 buildProgram 之前)。
void init();

/// 设置缓存读写目录 (相对/绝对均可)。未设置时使用默认 (exe旁 .cache\shader_cache\gl\)。
void setCacheDir(const char* dir);

/// 构建一个 program:
///   - 命中 cache: glProgramBinary 直接装载 (跳过编译/链接)
///   - 未命中:    编译所有 shader + 链接, 成功后写 cache
///
/// name:      逻辑名 (用于日志/调试, 不参与 cache key)
/// stageCount/shaderTypes/shaderSources: 多 stage 描述
///   shaderTypes[i] ∈ GL_VERTEX_SHADER / GL_FRAGMENT_SHADER / GL_COMPUTE_SHADER ...
/// srcLabels:  (可选) 各 stage 源文件路径标签, 编译失败时错误文本报
///   "compile error [srcLabels[i]]: ..." (热重载报错必须带出错文件路径);
///   对应 stage 传 nullptr 时退回 name。
///
/// 返回 program id (>0) 或 0 (失败)。
unsigned int buildProgram(const char* name,
                          int stageCount,
                          const unsigned int* shaderTypes,
                          const char* const* shaderSources,
                          const char* const* srcLabels = nullptr);

/// 单 shader 源码便利接口 (VS+FS)。vsLabel/fsLabel 为各自源文件路径。
unsigned int buildProgramVSFS(const char* name, const char* vsSrc, const char* fsSrc,
                              const char* vsLabel = nullptr, const char* fsLabel = nullptr);

/// 单 compute shader 便利接口。
unsigned int buildProgramCS(const char* name, const char* csSrc,
                            const char* srcLabel = nullptr);

/// 吊销进程内复用条目 — 调用方删除 program 对象(热重载adopt换装/
/// shutdown清场)时同步调用, 防 buildProgram 内存命中返回已删除的悬垂id。
/// 未注册的id静默忽略; 可任意线程调用。
void forgetProgram(unsigned int prog);

/// 程序签名 — 与 buildProgram 的 cache key 完全一致(name 仅作可读
/// 前缀, 不参与哈希; 须传相同 name 才能比对)。纯函数(不触碰缓存/touch集),
/// 供调用方在构建前比对"内容是否变化", 零成本跳过冗余重建(如粒子系统启动
/// 期 init泵/stage泵/热重载派发的多重触发收敛)。须持 GL context(driver
/// 签名在 init 时经 glGetString 采集)。任一源码为 NULL 返回空串(不可比对)。
/// 与 buildProgram 同一 cacheKey(线程安全: init 后 driverSig 只读)。
std::string keyFor(const char* name,
                   int stageCount,
                   const unsigned int* shaderTypes,
                   const char* const* shaderSources);
std::string keyForVSFS(const char* name, const char* vsSrc, const char* fsSrc);
std::string keyForCS(const char* name, const char* csSrc);

/// 命中 cache 的次数 (本次进程), 用于日志诊断。
int hitCount();
/// 未命中而走完整编译的次数。
int missCount();
/// 源码编译耗时>500ms 的次数(NV驱动GLCache冷 — gen 完成度诊断:
/// >0 说明本进程仍在付全量优化, 首跑可能同样冷)。
int slowCount();

/// 清理缓存目录中的陈旧 .bin（按文件年龄>7天淘汰，孤儿清理）。
/// 内容寻址缓存在源码变更后留下旧 hash 孤儿文件，增量重建模式下由
/// gen-shader-cache 流程结束时调用。返回删除数。
int pruneOrphans();

/// 最近一次 buildProgram 编译/链接失败的驱动 infoLog（跨线程安全）。
/// 粘性 — 仅失败时覆写, 成功/命中不清空(批量构建时先失败者的infoLog
/// 不被后续成功清除)。调用方以返回值判成败, 仅失败路径读取。
const char* lastBuildError();

/// 本次进程累计编译/链接失败次数（不因成功清零）。gen-shader-cache
/// 退出码消费: >0 → exit 3 (构建/安装可据此阻断坏 shader 静默发布)。
int errorCount();

/// 构建结果通知回调(#2077: lua事件shader_compiled的数据源)。
/// buildProgram 每次返回前在调用线程(GL后台编译/粒子worker等)同步调用:
///   name=逻辑名, ok=成败, cached=true(binary命中/进程内复用, 零编译),
///   ms=编译耗时(cached=0)。回调须轻量(如仅投递事件); setBuildNotify
/// 与 buildProgram 无锁序约束(set仅进程早期接线一次)。
using BuildNotify = void (*)(const char* name, bool ok, bool cached,
                             double ms, void* user);
void setBuildNotify(BuildNotify fn, void* user);

} // namespace glShaderCache
