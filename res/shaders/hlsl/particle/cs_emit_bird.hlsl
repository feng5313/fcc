// ============================================================================
// [cs_emit_bird.hlsl] 发射单元bird: 飞鸟 (pt5, 3D飞行/鸟群编队/椋鸟群背缘出生)
// #2597 cs_emit拆分§3.1 — 行为域门=bhG==5 (alias→5动态类型同入);
// 片段源零修改(type/cs_emit_bird.hlsl原样, 块内return=归还配额语义不变)。
// build-bump ocean-impact-phys7: 出生俯仰回角度模型
// ============================================================================
#define EMIT_HOST 5u
#define EMIT_U_BIRD
#include "cs_emit_base.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    #include "cs_emit_gate.hlsl"
    #include "cs_emit_mid.hlsl"
    #include "type/cs_emit_bird.hlsl"    // 飞鸟 (pt5): 3D飞行/编队/椋鸟背缘出生
    #include "cs_emit_post.hlsl"
}
