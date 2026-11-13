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
    // (#12902七②)uv.y翻转为像素同向: 原uv=p时clip y+1(屏幕顶)对应uv.y=1,
    // 而纹理uv.y=0=第一行=渲染像素y=0(屏幕顶) — S3写入与S3b采样间存在
    // 一次隐式y翻转(实测交互烟带镜像). uv.y=1-p.y后: 屏幕底uv.y=0=纹理
    // 底行, S3/S3b恒等无翻转; PSMain wxy.y=(uv.y-0.5)=屏幕顶世界y+正确
    o.uv = float2(p.x, 1.0 - p.y);
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}
