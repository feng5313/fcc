
// ============================================================================
// gs_ocean_grid_so.hlsl — SO 顶点捕获直通 GS (#2218 风主令: grid数据=顶点坐标)
//
// POINTLIST 拓扑重放 VB: 每顶点跑一遍 VS 后经本 GS 直通 wp(位移后世界坐标)
// 到流输出 — D3D11_SO_NO_RASTERIZED_STREAM (不光栅化, 零像素开销, 不劫持
// 正常渲染画面)。CPU 侧 CopyResource→staging Map→逐帧落盘 float32 xyz。
// 输入签名必须与 vs_ocean_grid.hlsl VS_OUT 完全一致 (linkage)。
// ============================================================================

struct VS_OUT {
    float4 pos : SV_POSITION;
    noperspective float2 iuv : TEXCOORD0;
    noperspective float2 scrUV : TEXCOORD1;
    noperspective float3 wp : TEXCOORD2;
    noperspective float2 xz0 : TEXCOORD3;
};

struct GS_OUT {
    noperspective float3 wp : TEXCOORD2;   // 位移后世界坐标 (唯一输出, 12B/顶点)
};

[maxvertexcount(1)]
void main(point VS_OUT input[1], inout PointStream<GS_OUT> stream) {
    GS_OUT o;
    o.wp = input[0].wp;
    stream.Append(o);
}
