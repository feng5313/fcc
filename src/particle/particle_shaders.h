#pragma once
// ============================================================================
// particle_shaders.h — GPU粒子系统GLSL着色器加载入口
//
// 所有GLSL源码位于 res/shaders/glsl/particle/*.glsl (顶层 glsl/ = OpenGL RHI 域,
// 与 hlsl/ DX11 域对称), 经 shaderMgr 从 <repo>\res\shaders(开发树直读) 或
// fpk vfs(安装版) 加载, 支持运行期热重载。
// 数据布局见原文件注释 (每粒子8*vec4=128字节; 常量单源=particle_system.h)。
// ============================================================================
#include "shader_manager.h"


namespace particles {

// === Compute Shader: 3D空气动力学物理步进 (落叶物理) ===
// 物理模型:
//   1. 朝向相关阻力: pitch决定迎风面积, 平展=高阻(慢), 竖立=低阻(快) →
//   间歇性下落
//   2. 动态压力驱动力矩: torque∝v², 旋转随下落加速 → 自动翻滚(autorotation)
//   3. 滚转升力: 旋转产生侧向力 → 滑翔/飘移
//   4. 快湍流: 时间频率提高10x → 可见飘动
//   5. 地面柔和消亡: 近地面减速+淡出, 不弹跳
// 源码见 res/shaders/glsl/particle/cs_physics.glsl (shaderMgr 加载+热重载)
static const char* kCS_Physics() { return shaderMgr::getSource("glsl/particle/cs_physics.glsl", "particles"); }
// === Compute Shader: 粒子发射 (3D旋转初始化) ===
// 源码见 res/shaders/glsl/particle/cs_emit.glsl (shaderMgr 加载+热重载)
static const char* kCS_Emit() { return shaderMgr::getSource("glsl/particle/cs_emit.glsl", "particles"); }
// === Compute Shader: 帧首 freeList 全量重建 ===
// 上一帧barrier后粒子数据静态 → CPU清零freeCount → 扫描窗口内
// 死槽原子游标入栈。
// 源码见 res/shaders/glsl/particle/cs_defrag.glsl (shaderMgr 加载+热重载)
static const char* kCS_Defrag() { return shaderMgr::getSource("glsl/particle/cs_defrag.glsl", "particles"); }
// === Compute Shader: Lua精确批出生 ===
// staging SSBO(binding=17, CPU批量写入) → 粒子槽: freeList弹槽协议与
// cs_emit主路径同源; 类型注册门控/own-domain texIdx/tag/pin/hue/fx通道。
// 源码见 res/shaders/glsl/particle/cs_lua_spawn.glsl (shaderMgr 加载+热重载)
static const char* kCS_LuaSpawn() { return shaderMgr::getSource("glsl/particle/cs_lua_spawn.glsl", "particles"); }
// === Compute Shader: Lua快照清场 ===
// snapshot_batch的clear阶段: uClearType匹配活粒子→窄写死态+orphan标记,
// 同帧physics的b1_recycle统一回收(bio槽/配额/freeList)。
// 源码见 res/shaders/glsl/particle/cs_lua_clear.glsl (shaderMgr 加载+热重载)
static const char* kCS_LuaClear() { return shaderMgr::getSource("glsl/particle/cs_lua_clear.glsl", "particles"); }
// === Compute Shader: Lua活粒子属性批更新 (set_state) ===
// staging SSBO(binding=18) 按(type,tag)精确匹配活粒子 → 原地改
// variant/hue/light/pin(0非钉/1,2钉住/3休眠) — 长寿粒子零kill零respawn
// 的数据驱动重绘。源码见 res/shaders/glsl/particle/cs_lua_setstate.glsl
static const char* kCS_LuaSetState() { return shaderMgr::getSource("glsl/particle/cs_lua_setstate.glsl", "particles"); }
// === Compute Shader: 活粒子压缩分类 (GPU-driven 渲染前置pass) ===
// 扫描 [0, uScanRange) 窗口, life>0 的粒子按渲染pass分类压缩到双索引列表:
//   meshIdx(binding=6): t0,1,2,3,5,8,11,12,16 → 合并mesh pass (VS按type选mesh范围)
//   bbIdx  (binding=8): t4,6,9,10,13         → billboard pass (t5飞鸟走mesh)
//   t7雨/t14水花/t15水波走独立fullscreen pass, 不入列表 (零实例开销)
// 计数: meshAlive[0]/bbAlive[1]/hailAlive[2], CPU帧首回读→下帧各pass实例数。
// 分类的必要性: 烟花(t13)爆发2万+活粒子时, 若mesh pass仍按总活数实例化,
// 2880顶点×6.4万实例=1.8亿VS顶点(halo再×2) → 30fps。分流后mesh pass实例数
// 与烟花无关, FPS稳定。
// 源码见 res/shaders/glsl/particle/cs_compact.glsl (shaderMgr 加载+热重载)
static const char* kCS_Compact() { return shaderMgr::getSource("glsl/particle/cs_compact.glsl", "particles"); }
// === 索引列表哨兵填充 CS — 排序前置pass ===
// 物理把 [meshAlive(本帧GPU活数), uPadded) 槽写入 0xffffffff 哨兵(key=+inf)。
// 必须物理填: bitonic网络含降序中间run, +inf哨兵会暂时上浮进有效区; 若只在
// 读侧虚拟化, swap会把有效条目挤入stale区永久丢失。
// 物理填+纯排序: 条目只在数组内重排, 最终升序把哨兵沉到尾部, 零丢失。
// 源码见 res/shaders/glsl/particle/cs_fill_sentinel.glsl (shaderMgr 加载+热重载)
static const char* kCS_FillSentinel() { return shaderMgr::getSource("glsl/particle/cs_fill_sentinel.glsl", "particles"); }
// === mesh pass 深度排序 (bitonic) — 透明粒子绘制顺序稳定 ===
// 键 = -pos.z → 升序 = z降序 = 远(z大)在前 → 实例0先画远处, over混合正确
// (引擎深度: z大=远; 透明over要求远先画近后画)
// 云雾(t11)排序键全局垫底 — 云雾粒子巨大(size可达~1000px)且与烟雾(t12)
// 发射域 z 完全重叠(posZ=0,sizeZ=200), bitonic按z交错 → 云雾随机后画大面
// 积覆盖烟雾(遮挡跳变)。给t11键加 -1e6 偏置(远超任何|z|≈几千的发射域):
// 云雾永远最先绘制(垫底), 被烟雾及其他mesh类粒子正确覆盖; 渲染几何不变
// (不移动世界z, 体积粒子perspFactor=1/(1+z*0.0005)移动z会改变大小)。
// 前置: kCS_FillSentinel 已把 [meshAlive, uPadded) 物理填哨兵 → 本CS纯排序,
// 有效条目永不出数组(中间降序run里哨兵上浮无害, 最终升序必沉尾), VS过滤哨兵
// 源码见 res/shaders/glsl/particle/cs_mesh_sort.glsl (shaderMgr 加载+热重载)
static const char* kCS_MeshSort() { return shaderMgr::getSource("glsl/particle/cs_mesh_sort.glsl", "particles"); }
// === billboard pass 深度排序 (bitonic) — 纯排序(哨兵由fill CS物理填) ===
// 键 = 渲染深度: billboard VS 先把 pos 绕X旋转(视角俯仰) → z2 = y*sa + z*ca,
// NDC深度用 z2 → 排序键必须同键; 取-z2升序 = z2降序 = 远→近(over正确)
// 源码见 res/shaders/glsl/particle/cs_bb_sort.glsl (shaderMgr 加载+热重载)
static const char* kCS_BbSort() { return shaderMgr::getSource("glsl/particle/cs_bb_sort.glsl", "particles"); }
// === 渲染VS: 3D billboard + 翻转效果 ===
// 源码见 res/shaders/glsl/particle/vs_particle.glsl (shaderMgr 加载+热重载)
static const char* kVS_Particle() { return shaderMgr::getSource("glsl/particle/vs_particle.glsl", "particles"); }
// === 渲染FS — Fire/Steam/Smoke: 业界标准本地体积光步进 ===
// 源码见 res/shaders/glsl/particle/fs_particle.glsl (shaderMgr 加载+热重载)
static const char* kFS_Particle() { return shaderMgr::getSource("glsl/particle/fs_particle.glsl", "particles"); }
// ============================================================================
// Mesh渲染: 使用3D网格顶点 (SSBO binding=4,5)
// ============================================================================
// 源码见 res/shaders/glsl/particle/vs_particle_mesh.glsl (shaderMgr 加载+热重载)
static const char* kVS_ParticleMesh() { return shaderMgr::getSource("glsl/particle/vs_particle_mesh.glsl", "particles"); }
// 源码见 res/shaders/glsl/particle/fs_particle_mesh.glsl (shaderMgr 加载+热重载)
static const char* kFS_ParticleMesh() { return shaderMgr::getSource("glsl/particle/fs_particle_mesh.glsl", "particles"); }
// === 全屏程序化雨丝 — 零 mesh / 零 billboard / 纯 FS ===
// 多层 hash 雨帘 + 风速倾斜 + 软胶囊剖面 (业界大气雨标准做法)
// 源码见 res/shaders/glsl/particle/vs_fullscreen_rain.glsl (shaderMgr 加载+热重载)
static const char* kVS_FullscreenRain() { return shaderMgr::getSource("glsl/particle/vs_fullscreen_rain.glsl", "particles"); }
// 源码见 res/shaders/glsl/particle/fs_fullscreen_rain.glsl (shaderMgr 加载+热重载)
static const char* kFS_FullscreenRain() { return shaderMgr::getSource("glsl/particle/fs_fullscreen_rain.glsl", "particles"); }
// ============================================================================
// GL水波模拟器 (jquery.ripples 语义移植, 256² RG32F 双FBO乒乓)
// 鱼群折射直采 GL sim 纹理。
// VS 复用 kVS_FullscreenRain 全屏大三角。
// ============================================================================
static const char* kFS_RippleDrop() { return shaderMgr::getSource("glsl/particle/fs_ripple_drop.glsl", "particles"); }
static const char* kFS_RippleUpdate() { return shaderMgr::getSource("glsl/particle/fs_ripple_update.glsl", "particles"); }
static const char* kFS_RippleRender() { return shaderMgr::getSource("glsl/particle/fs_ripple_render.glsl", "particles"); }
} // namespace particles
