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
///
/// 返回 program id (>0) 或 0 (失败)。
unsigned int buildProgram(const char* name,
                          int stageCount,
                          const unsigned int* shaderTypes,
                          const char* const* shaderSources);

/// 单 shader 源码便利接口 (VS+FS)。
unsigned int buildProgramVSFS(const char* name, const char* vsSrc, const char* fsSrc);

/// 单 compute shader 便利接口。
unsigned int buildProgramCS(const char* name, const char* csSrc);

/// 命中 cache 的次数 (本次进程), 用于日志诊断。
int hitCount();
/// 未命中而走完整编译的次数。
int missCount();

/// #1631 B4: 删除缓存目录中本次进程未 touch 过的 .bin（孤儿清理）。
/// 内容寻址缓存在源码变更后留下旧 hash 孤儿文件，增量重建模式下由
/// gen-shader-cache 流程结束时调用。返回删除数。
int pruneOrphans();

/// #1822: 最近一次 buildProgram 编译/链接失败的驱动 infoLog（跨线程安全）。
/// 成功/缓存命中时清空。供 RPC/诊断查询编译失败原因（此前只走 dbgPrint
/// 调试器通道, 无 debugger 时无法获知失败原因）。
const char* lastBuildError();

/// #1869: 本次进程累计编译/链接失败次数（不因成功清零）。gen-shader-cache
/// 退出码消费: >0 → exit 3 (构建/安装可据此阻断坏 shader 静默发布)。
int errorCount();

} // namespace glShaderCache
