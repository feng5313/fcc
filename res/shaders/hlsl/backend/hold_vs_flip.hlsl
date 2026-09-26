// #2038 左右翻转(风主指令): 翻转渲染完成的FB — 全屏三角形镜像blit顶点着色器。
// 与 hold_vs.hlsl 同构(全屏三角, v: NDC顶=uv0), 区别: U按镜像轴翻转 —
// 输出像素 x' 采样源像素 x = 2*cx - x' (cx=图像显示中心, 经cbuf传入归一化u)。
// 镜像轴取图像中心(同旋转的"绕中心变换"语义): 命中测试等中心对称逻辑不变。
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
cbuffer FlipCB : register(b0) {
    float mirrorUC;   // 镜像轴(归一化u: cx/宽度)
    float3 _pad;
};
VSOut main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv0 = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv0 * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    // 源uv.x = 2*mirrorUC - (ndc.x+1)/2 ; v同hold_vs (NDC顶=v0)
    o.uv = float2(2.0 * mirrorUC - (o.pos.x + 1.0) * 0.5, (1.0 - o.pos.y) * 0.5);
    return o;
}
