// ============================================================================
// [cs_emit_fish.hlsl] 发射单元fish: 鱼群 (pt6, yaw锚角/EMA初值) + 出生
// 预检/出生域重写 (cs_emit_fishspawn, 同类型流程依赖: 预检在配额/槽位
// 分配后执行, 块内return=归还配额 — 两片段必须同线程顺序执行, 故合并
// 本单元不可再拆)。
// #2597 cs_emit拆分§3.1 — 行为域门=bhG==6 (内置鱼群+alias→6动态鱼缸);
// 片段源零修改; 鱼出生采样库=cs_emit_fish_lib.hlsl(仅本单元消费)。
// build-bump ocean-impact-phys7: 出生俯仰回角度模型
// ============================================================================
#define EMIT_HOST 6u
#define EMIT_U_FISH
#include "cs_emit_base.hlsl"
#include "cs_emit_fish_lib.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    #include "cs_emit_gate.hlsl"
    #include "cs_emit_mid.hlsl"
    #include "type/cs_emit_fish.hlsl"    // 鱼群 (pt6): yaw锚角/EMA初值
    // isVolType 已在 mid 尾部声明 (与原L899位置语义等价, 片段零消费已核)
    #include "type/cs_emit_fishspawn.hlsl"  // 鱼群出生预检/出生域重写 (pt6, 块内return=归还配额)
    #include "cs_emit_post.hlsl"
}
