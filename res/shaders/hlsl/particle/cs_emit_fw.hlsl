// ============================================================================
// [cs_emit_fw.hlsl] 发射单元fw: 烟花 (pt13, 弹径斜坡/盘龙/迫击炮火花/
// fwKindAlive随机种类/烟花随机色)
// #2597 cs_emit拆分§3.1 — 行为域门=bhG==13; 烟花专属块(texIdx随机种类选择/
// 烟花色/fwKindAlive/fwSfx)在mid/post内按EMIT_U_FW宏门生效; 片段源零修改。
// build-bump ocean-impact-phys7: 出生俯仰回角度模型
// ============================================================================
#define EMIT_HOST 13u
#define EMIT_U_FW
#include "cs_emit_base.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    #include "cs_emit_gate.hlsl"
    #include "cs_emit_mid.hlsl"
    #include "type/cs_emit_fw.hlsl"      // 烟花 (pt13): 弹径斜坡/盘龙
    #include "cs_emit_post.hlsl"
}
