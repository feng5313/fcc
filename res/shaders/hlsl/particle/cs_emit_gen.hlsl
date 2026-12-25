// ============================================================================
// [cs_emit_gen.hlsl] 发射单元gen: 通用域 — 无专属type/片段的类型
// (叶0/花瓣1/轻飘2/纸3/雨7/闪电9/云雾11/烟雾12/水花14/水波15/昆虫16/
// 泡泡17/static18 + 动态own-domain≥18 + alias→上述域的动态类型)。
// #2597 cs_emit拆分§3.1 — 门=排除特化六类(4/5/6/8/10/13, 见gate);
// 含鱼初速块(alias动态类型前置)/叶反推/mode5/z分层/内置switch全case/
// isVolType非火部分; mid/post宏门按EMIT_U_GEN生效。
// build-bump ocean-impact-phys7: 叶/雪出生俯仰回角度模型
// ============================================================================
#define EMIT_U_GEN
#include "cs_emit_base.hlsl"
#include "hlsl/particle/common/plant_shape.hlsl"

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    #include "cs_emit_gate.hlsl"
    #include "cs_emit_mid.hlsl"
    #include "cs_emit_post.hlsl"
}
