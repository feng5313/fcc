// vs_mesh_bird — 飞鸟(t5)渲染宿主 (#2597 B2, 同vs_mesh_fish模式)
// bird专批(birdIdx=B1 typeIdx域0)恒全t5 → VS_FORCE_TYPE=5常量折叠;
// mega残不含t5(B1分流)uber零变化。
#define VS_FORCE_TYPE 5
#include "hlsl/particle/vs_particle_mesh.hlsl"
