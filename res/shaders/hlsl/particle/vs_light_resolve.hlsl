// 流光点光resolve全屏大三角(事务#2416) — 与内嵌kFxaaVS同源
// (SV_VertexID属性化无关; 3顶点(0,0)(2,0)(0,2), 屏内uv∈[0,1]).
// 独立文件而非复用gpu_->boxVS: boxVS仅ssAA路径kick创建(默认关=null),
// null VS draw=GPU挂起; 本文件走vs_particle同款文件编译+gen预热路径.
struct VsOut { float4 pos : SV_Position; float2 vUV : TEXCOORD0; };
VsOut VSMain(uint vid : SV_VertexID) {
    VsOut o;
    float2 p = float2((float)((vid << 1) & 2), (float)(vid & 2));
    o.vUV = p;
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}
