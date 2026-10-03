
// 全屏 triangle-strip quad VS — UV(0,0)=左上 (D3D 纹理 V=0)
// 与 ripples/vs_top_left.hlsl 同构 (sky/ocean 组共用一份, 内容寻址缓存命中)
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VS_OUT main(uint vid : SV_VertexID) {
    VS_OUT o;
    float2 p[4] = { float2(-1,-1), float2(+1,-1), float2(-1,+1), float2(+1,+1) };
    float2 u[4] = { float2(0,1), float2(1,1), float2(0,0), float2(1,0) };
    o.pos = float4(p[vid], 0, 1);
    o.uv = u[vid];
    return o;
}
