
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VS_OUT main(uint vid : SV_VertexID) {
    VS_OUT o;
    float2 pts[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };
    // 零拷贝 interop: GL FBO 与 DX 共享同一 D3D 纹理，屏幕Y与纹理V同向
    float2 uvs[4] = { float2(0,1), float2(1,1), float2(0,0), float2(1,0) };
    o.pos = float4(pts[vid], 0, 1);
    o.uv = uvs[vid];
    return o;
}
