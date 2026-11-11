// ============================================================================
// vs_smoke_tri.hlsl — #2669 烟雾3D体积云: 全屏大三角VS(S3 march/S3b上采样共用)
// 属性化无关3顶点大三角 — 屏内uv∈[0,1](D3D标准系)。独立于FXAA内嵌懒编译
// kFxaaVS(其未触发时null=Draw无VS→硬件TDR, 实锤) — 场管线自持。
// ============================================================================
struct VsOut {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
};

VsOut VSMain(uint vid : SV_VertexID) {
    VsOut o;
    float2 p = float2((float)((vid << 1) & 2), (float)(vid & 2));
    o.uv = p;
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}
