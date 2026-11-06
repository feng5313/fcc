// fs_mesh_fish — 鱼类(t6)像素宿主 (#2597 B2 per-type特化)
// PS_FORCE_TYPE=6 → fs_particle_mesh的mainBody/volDensity全部type分支
// 编期常量折叠; 皮肤片段(type/fs_fish.hlsl)经uber原序拼接零修改。
// 与vs_mesh_fish配对绑鱼专批; uber(体积域/鱼眼水下MRT等全模式)不定义
// 宏零变化。⚠宿主豁免激活集过滤(#2597 B2)恒全量。
#define PS_FORCE_TYPE 6
#include "hlsl/particle/fs_particle_mesh.hlsl"
