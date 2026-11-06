// vs_mesh_fish — 鱼类(t6)渲染宿主 (#2597 B2 per-type特化)
// 单源特化: VS_FORCE_TYPE=6 → uber(vs_particle_mesh)全部type行为分支
// 编译期常量折叠(前端死代码消除); 鱼专批(B1 fishIdx列表)由cs_compact
// 保证全bh6 → type钩子与运行时严格等价(动态鱼alias=6同走t6分支)。
// ⚠VS_HOST_FISH: 鱼批含动态鱼缸(bh6, meshInfo自有命名空间) — ti/typeF
// 保留运行时原始值(仅行为分支折叠), 动态鱼mesh寻址不破坏。
// uber自身(mega-draw/caster/-3各pass画meshIdx残)不定义宏零行为变化。
// 片段源零修改(type/vs_fish_a/b/c.hlsl经uber原序拼接)。
// ⚠ 宿主豁免激活集过滤(shader_manager #2597 B2): 恒全量自有片段。
#define VS_FORCE_TYPE 6
#define VS_HOST_FISH 1
#include "hlsl/particle/vs_particle_mesh.hlsl"
