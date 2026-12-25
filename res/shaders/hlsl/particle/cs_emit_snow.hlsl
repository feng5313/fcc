// ============================================================================
// [cs_emit_snow.hlsl] 发射单元snow: 雪雹陨石家族 (pt8, 家族坠速/陨石弹道/
// #10150出生落点反推)
// #2597 cs_emit拆分§3.1 — 行为域门=bhG==8; 片段源零修改。
// build-bump ocean-impact-phys7: 雪雹出生俯仰回角度模型
// ============================================================================
#define EMIT_HOST 8u
#define EMIT_U_SNOW
#include "cs_emit_base.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    #include "cs_emit_gate.hlsl"
    #include "cs_emit_mid.hlsl"
    #include "type/cs_emit_snow.hlsl"    // 雪雹 (pt8): 家族坠速/陨石弹道
    #include "cs_emit_post.hlsl"
}
