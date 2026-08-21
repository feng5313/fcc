
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VS_OUT main(uint vid : SV_VertexID) {
    VS_OUT o;
    float2 pts[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };
    // PBO回读路径: glReadPixels bottom-up → DX row0=GL底 → 需V翻转
    float2 uvs[4] = { float2(0,0), float2(1,0), float2(0,1), float2(1,1) };
    o.pos = float4(pts[vid], 0, 1);
    o.uv = uvs[vid];
    return o;
}
