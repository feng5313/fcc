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

/// 全局内容版本: 每次任一文件内容实际变化 +1。子系统可用它做代数比对
/// (如 dx11_ripples 的 shaderGen)。
unsigned version();

/// 诊断: 本进程触发热重载的次数。
int reloadCount();

} // namespace shaderMgr
