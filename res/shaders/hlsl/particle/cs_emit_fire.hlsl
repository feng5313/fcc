// ============================================================================
// [cs_emit_fire.hlsl] 发射单元fire: 火焰 (pt10, 强度坍缩/喷射角/烛火喷枪)
// #2597 cs_emit拆分§3.1 — 行为域门=bhG==10; isVolType块(pt10分支)在本单元
// 生效(mid已按宿主折叠 isVolType=true); 片段源零修改。
// build-bump ocean-impact-phys7: 出生俯仰回角度模型
// ============================================================================
#define EMIT_HOST 10u
#define EMIT_U_FIRE
#include "cs_emit_base.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    #include "cs_emit_gate.hlsl"
    #include "cs_emit_mid.hlsl"
    #include "type/cs_emit_fire.hlsl"    // 火焰 (pt10): 强度坍缩/喷射角
    #include "cs_emit_post.hlsl"
}
