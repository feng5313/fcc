
cbuffer Constants : register(b0) { float4x4 uMVP; };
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
    }
    o.pos = mul(uMVP, float4(xy, 0, 1));
    o.uv = i.uv;
    return o;
}
