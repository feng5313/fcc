
cbuffer Constants : register(b0) { float4x4 uMVP; float4 uUvRect; };
// (#2878风主令·所有模式共用渲染代码) uUvRect=(scaleU,scaleV,offU,offV):
// 顶点UV仿射变换 — 同一张"画布子区域"矢量RT可贴到整图UV域的物理变形网格
// (WARP/mesh路径), 使看图/编辑/WARP/退出交接共用同一RT与同一MVP数学,
// 仅显示载体(mesh变形 vs quad平面)不同; 恒等(1,1,0,0)=原语义逐位不变。
cbuffer DeformCB : register(b1) { uint g_DeformEnabled; uint g_VertexCount; float2 g_pad; };
StructuredBuffer<float4> g_DeformBuffer : register(t0);
struct VS_IN { float3 pos : POSITION; float2 uv : TEXCOORD0; };
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VS_OUT main(VS_IN i, uint vid : SV_VertexID) {
    VS_OUT o;
    float2 xy = i.pos.xy;
    if (g_DeformEnabled != 0 && vid < g_VertexCount) {
        float4 def = g_DeformBuffer[vid];
        xy = def.xy;
        // 网格边界行钉边 — 布料初始冲量振荡期边界顶点可短暂内缩
        // (ndcY=1-ε → 屏幕顶/底1~4行三角形缺失 → 露DComp黑背景=闪现横条;
        //  外扩则露出图片外黑边)。冲量方向随机 → 顶或底随机黑条。
        // rest位于网格边(i.pos=±1)的顶点钳制在[±0.999, ±1.001]窄带
        // — 永远贴屏边绘制, 物理照常(振荡自然衰减), 仅渲染钉边。
        if (i.pos.x > 0.999)  xy.x = clamp(xy.x,  0.999,  1.001);
        else if (i.pos.x < -0.999) xy.x = clamp(xy.x, -1.001, -0.999);
        if (i.pos.y > 0.999)  xy.y = clamp(xy.y,  0.999,  1.001);
        else if (i.pos.y < -0.999) xy.y = clamp(xy.y, -1.001, -0.999);
    }
    o.pos = mul(uMVP, float4(xy, 0, 1));
    o.uv = i.uv * uUvRect.xy + uUvRect.zw;
    return o;
}
