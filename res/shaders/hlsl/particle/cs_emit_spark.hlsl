// ============================================================================
// [cs_emit_spark.hlsl] 发射单元spark: 流光 (pt4, 含萤火虫/流星变体)
// #2597 cs_emit拆分§3.1 — 行为域门=bhG==4 (alias→4动态类型同入);
// 片段源零修改(type/cs_emit_spark.hlsl原样); 旧单体cs_emit.hlsl保留
// (FCC_EMIT_SPLIT=0回退链/金标准对照)。
// build-bump meteor-wake: 四分之一速度，余迹时长按粒径确定
// ============================================================================
#define EMIT_HOST 4u
#define EMIT_U_SPARK
#include "cs_emit_base.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    #include "cs_emit_gate.hlsl"
    #include "cs_emit_mid.hlsl"
    // 类型大case (#10646 拆分至 type/ 模块, #2597起本单元恒含本类型片段):
    // 各模块=独立if(pt==Nu){...}(case互斥+break语义, 等价原switch分支)
    #include "type/cs_emit_spark.hlsl"   // 流光 (pt4): 10变体/萤火虫/流星
    #include "cs_emit_post.hlsl"
}
